/*
 * (hakios) This is vcvkk's plug-in (github.com/vcvkk/darwin-redwood, branch hakios-workspace, userland/src/HakiosMetal.m
 * at eb9fdf5), the one that serves CoreAnimation's window server, with what this tree adds for it: CoreAnimation's
 * shaders chosen by pipeline (hm_bitcode_for()), QuartzCore's pipeline library given a default.metallib, stand-ins for
 * functions the library lacks (hm_stand_ins), and the device shown to the window server alone (metal_all=1: all).
 * Built instead of hakios-metal's plug-in with METAL_PLUGIN=ca (userland/userland/build.sh); the library it needs comes from
 * tools/ca-metallib.py.
 */
/*
 * HakiosMetal: the Metal plug-in of hakios, over the C interface of hakios-metal.
 *
 * Metal.framework finds a GPU by reading MetalPluginName and MetalPluginClassName off the IOAcceleratorES service
 * (docs: the kernel's IOAcceleratorES::setProperties, behind boot-arg metal=1), opens
 * /System/Library/Extensions/<name>.bundle with NSBundle, takes the class the second property names and sends it
 * -initWithAcceleratorPort:. That object is the device; everything Metal does afterwards it does by sending that object
 * and the objects it hands out the selectors of its protocols. This file is those objects. The GPU work itself -- memory,
 * the compiler, command buffers, the ring -- is hakios-metal's (include/hakios-metal/hakios_metal.h), linked in as a
 * static library; nothing here touches a register or a packet.
 *
 * What is written here is written against MEASUREMENTS, taken with an earlier Gallium-based plug-in on the same
 * phone (iOS 16.5, Metal 306.6.4). Each one is a thing that aborted a process before it was known:
 *
 *   - the device class subclasses Metal's private _MTLDevice DIRECTLY. The symbol _OBJC_CLASS_$__MTLDevice links
 *     because IOGPU.framework imports it; IOGPUMetalDevice, the class Apple's own driver subclasses, cannot be used
 *     because its init opens the accelerator with IOServiceOpen type 1, which this kernel refuses.
 *   - the contract MTLAddDevice puts on that object is FOUR methods and one protocol: -initWithAcceleratorPort: not
 *     nil, -featureProfile (0 is the lowest value whose limits table fills; 2, 3 and 10-12 abort inside Apple's
 *     initLimits), -maxBufferLength non-zero, -supportsVertexAmplificationCount:, and conformance to <MTLDeviceSPI>,
 *     which is private, requires 337 methods and is declared here at runtime with class_addProtocol. Both
 *     conformsToProtocol: checks in MTLAddDevice are asserts: a class without the protocol does not get a nil, it
 *     gets abort(), and a daemon that aborts is restarted by launchd (88 crashes in 100 s, measured).
 *   - Apple's own ivars are never laid out here: the few that have to be touched are found BY NAME with
 *     class_getInstanceVariable, in the Metal this code is actually running against.
 *   - -[_MTLCommandQueue initWithDevice:descriptor:] and -[_MTLComputePipelineState
 *     initWithDevice:pipelineStateDescriptor:] assert a non-nil descriptor; the first version of each in the earlier
 *     plug-in passed nil and was killed by it.
 *   - -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] waits on the queue's 64-slot
 *     semaphore, and nothing in Metal signals it for a driver that does its own completion: the 65th -commandBuffer
 *     blocked for four minutes. The slot is given back here when the command buffer completes.
 *   - -[_MTLCommandEncoder initWithCommandBuffer:] retains the command buffer and -endEncoding is the only thing that
 *     releases it; -[_MTLCommandEncoder dealloc] aborts with "Command encoder released without endEncoding" (43 times
 *     in one boot). Every -endEncoding here calls super.
 *   - -commitWithDeadline: is an abstract method of _MTLCommandBuffer (its body is doesNotRecognizeSelector:), so it
 *     has to be overridden; so is -setThreadgroupPackingDisabled: of _MTLCommandEncoder.
 *   - -[_MTLDevice compiler] is a nil-stub and both pipeline entry points route through it, so a driver that leaves
 *     them alone gets nil and no reason. Metal parses .metallib containers itself (newLibraryWithData: asks the driver
 *     nothing) and the function's AIR is one call away: -[_MTLFunction bitcodeData] (<MTLFunctionSPI>) returns the
 *     function's module in LLVM's 0x0B17C0DE wrapper, the same bytes hakios-metal's own reader finds (checked by
 *     checksum on every function of a system library). So the pipeline-state entry points are overridden, as Apple's
 *     own AGX driver overrides them, and the bitcode goes to hakios_metal_kernel_compile_bitcode.
 *   - -targetDeviceInfo is a nil-stub of _MTLDevice that respondsToSelector: says yes to, and its one caller
 *     (QuartzCore asking for its precompiled pipeline library) dereferences the answer: 44 crashes in one boot. It is
 *     answered with a real struct, as Apple's own branch for a device that does not respond would fill one.
 *   - rendering (read off the shared cache of this image, 20F66, with the earlier work's tools): the render pipeline
 *     state's base class is _MTLRenderPipelineState, whose designated initialiser -initWithDevice:pipelineStateDescriptor:
 *     (0x181a294dc) opens the validation context "Render Pipeline Descriptor Validation", asserts "device must not be
 *     nil." / "device is not a MTLDevice." / "desc must not be nil." / "desc is not a MTLRenderPipelineDescriptor." and
 *     one rule about tessellationFactorScaleEnabled with indirect command buffers, then reads label (copied),
 *     supportIndirectCommandBuffers, textureWriteRoundingMode, meshFunction and, with one, the two mesh threadgroup
 *     limits -- and NOT the vertex or fragment function, the colour attachments, the vertex descriptor or the sample
 *     counts. Every one of those is this plug-in's to read, so the pipeline is validated here before super sees the
 *     descriptor (the context's end is the abort of the sampler lesson). There is no _MTLRenderCommandEncoder: Apple's
 *     render encoder descends from _MTLCommandEncoder through IOGPUMetalCommandEncoder, so the plug-in's descends from
 *     _MTLCommandEncoder directly, as the compute one does; -[_MTLCommandBuffer renderCommandEncoderWithDescriptor:]
 *     does not exist (the selector is the public protocol's and the driver's command buffer answers it, as
 *     AGXA11FamilyCommandBuffer does), and -[IOGPUMetalRenderCommandEncoder initWithCommandBuffer:descriptor:] drops
 *     the pass descriptor: the attachments are read here, in full, and nothing of Metal's reads them again.
 *
 * And one rule that is a measurement too: EVERYTHING THIS FILE DOES NOT IMPLEMENT REFUSES OUT LOUD. Of the 563
 * methods the earlier plug-in grew, 181 answered nil, zero or nothing without a line anywhere, and a nil without a
 * line was the failure mode that cost the most boots: a blit encoder answering nil silently hid that the window
 * server asked for a texture copy in every boot anybody had read. So every selector a Metal protocol declares and this
 * file does not answer goes through -forwardInvocation: (hm_forward below), which prints the selector, the class and
 * the caller once (then on powers of two, with the count) and returns zeros, which is what Metal's own nil-stubs
 * return; a selector no protocol declares prints the same line and then raises, which is what Metal's own abstract
 * methods do. Nil-stubs INHERITED from Metal's base classes stay silent -- the runtime cannot tell them from a real
 * method, and only reading the cache can (the private tree's components/metal/tools/metal/absmeth.py did) -- which is why the ones
 * known to matter are overridden by name here.
 *
 * Every line carries the process it was written by: a driver is a library, several Metal clients may be alive in one
 * boot, and a refusal nobody can attribute is half a refusal. Manual reference counting throughout (no ARC): the file
 * sends objc_msgSend by hand and installs protocols at runtime, and the private base classes are declared by name
 * only, nothing of their layout.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <notify.h>
#include <dispatch/dispatch.h>
#include <os/lock.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <execinfo.h>
#include <ptrauth.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios-metal/hakios_metal.h"
#include "ca_paths.h"
#include "stitch_cache.h"
#include "frame_score.h"
#include "shadow_copy.h"
#include "glyph_dump.h"
#include "hm_caps.h"

/* --- printing ----------------------------------------------------------------------------------------------- */

static void hm_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int hm_print_null;       /* stderr is /dev/null and the console would not open: lines go to the kernel instead */
static int hm_print_fd = -1;    /* where hm_print writes: stderr, the console, or (metal_m2v=1) a copy of stderr kept aside */
static void hm_print_out(const char *line);
static bool hm_print_held(const char *line);

/* To stderr, as one write: a launchd job's stderr is the console (userland/userland/mkjobs.py sets StandardErrorPath) and its
 * stdout is nowhere, so the window server's lines -- the client this plug-in is for -- reached no log while they went
 * to stdout; one write keeps two threads' lines from interleaving. Flushed every time for the same reason as before:
 * the processes that reach a refusal are the ones that then abort, and a line not written dies with them. */
static void
hm_print(const char *fmt, ...)
{
	static char who[96];
	char line[1024];
	va_list ap;
	int n;

	if (who[0] == '\0') {
		snprintf(who, sizeof(who), "HakiosMetal[%s %d]", getprogname(), getpid());
	}
	n = snprintf(line, sizeof(line), "%s: ", who);
	va_start(ap, fmt);
	if (vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap) >= (int)(sizeof(line) - (size_t)n)) {
		line[sizeof(line) - 2] = '\n';   /* (cut: the line still ends where a line ends) */
	}
	va_end(ap);
	if (hm_print_held(line)) {
		return;   /* (kept for hm_print_release(): a thread inside the statistics lock, see hm_print_hold()) */
	}
	hm_print_out(line);
}

/*
 * boot-arg metal_print_defer=0 turns this off (default on): the lines one thread prints while it holds the statistics
 * lock (hm_fps.lock: the completion thread's per-buffer bookkeeping and, every 2 s, the window's 40 to 60 "fps:" lines)
 * are kept in memory and written after the lock is let go, not one write(2) each inside it. The render thread takes
 * the same lock at every commit (hm_fps_commit, hm_fps_encoded), so every write made under it was time the window
 * server's next frame could wait: in logs/134554-run.log a window is about 50 lines of 200-700 bytes, each a system
 * call into the console. Only the holding thread's lines are kept (a thread-local flag); the order of its own lines is
 * the same, they come out a few hundred microseconds later. Each kept line is still one write, as before, so the
 * console's lines stay whole. 256 KB at most are kept; past that (or if memory cannot be had) a line is written at
 * once, as with the switch off.
 */
static __thread int hm_hold_on;
static __thread char *hm_hold_buf;
static __thread size_t hm_hold_len, hm_hold_cap;

static bool
hm_print_defer_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_print_defer=0") != NULL ? 0 : 1;
	}
	return on != 0;
}

static void
hm_print_hold(void)
{
	hm_hold_on = 1;
}

/* a line kept (yes) or to be written now (no); each kept line as its length (two bytes) and its bytes */
static bool
hm_print_held(const char *line)
{
	const size_t n = strlen(line);

	if (!hm_hold_on || n > 0xffff) {
		return false;
	}
	if (hm_hold_len + n + 2 > hm_hold_cap) {
		const size_t want = MAX(hm_hold_cap * 2, (size_t)16384);
		char *grown;

		if (hm_hold_len + n + 2 > want || want > 262144 || (grown = realloc(hm_hold_buf, want)) == NULL) {
			return false;
		}
		hm_hold_buf = grown;
		hm_hold_cap = want;
	}
	hm_hold_buf[hm_hold_len] = (char)(n & 0xff);
	hm_hold_buf[hm_hold_len + 1] = (char)(n >> 8);
	memcpy(hm_hold_buf + hm_hold_len + 2, line, n);
	hm_hold_len += n + 2;
	return true;
}

/* the kept lines written, in their order, each one write as hm_print's (called with the lock let go) */
static void
hm_print_release(void)
{
	char line[1024 + 2];

	hm_hold_on = 0;
	for (size_t at = 0; at + 2 <= hm_hold_len;) {
		const size_t n = (size_t)(unsigned char)hm_hold_buf[at] | (size_t)(unsigned char)hm_hold_buf[at + 1] << 8;

		if (at + 2 + n > hm_hold_len) break;
		if (n < sizeof(line)) {
			memcpy(line, hm_hold_buf + at + 2, n);
			line[n] = 0;
			hm_print_out(line);
		}
		at += 2 + n;
	}
	hm_hold_len = 0;
}

static void
hm_print_out(const char *line)
{
	/* An application's stderr is /dev/null (a launchd job's is the log); there the line goes to the console instead, as
	 * libhakios.sb.dylib's does in the programs it is given to, so that what this plug-in says inside Maps is read too */
	{
		int fd = hm_print_fd;

		if (fd < 0) {
			struct stat err, null;

			fd = 2;
			if (fstat(2, &err) == 0 && stat("/dev/null", &null) == 0 && S_ISCHR(err.st_mode) && err.st_rdev == null.st_rdev) {
				int console = open("/dev/console", O_WRONLY | O_NOCTTY);

				if (console >= 0) fd = console; else hm_print_null = 1;
			}
		}
		hm_print_fd = fd;
		/* no console either (a sandboxed process): the kernel log, through the GPU connection once it is open */
		if (fd == 2 && hm_print_null) {
			(void)hakios_metal_kernel_log(line, strlen(line));
		} else {
			(void)!write(fd, line, strlen(line));
		}
	}
}

/* a sentence that is true every time and says nothing new after the first */
#define HM_ONCE(...)							\
	do {								\
		static BOOL hm_said_;					\
									\
		if (!hm_said_) {					\
			hm_said_ = YES;					\
			hm_print(__VA_ARGS__);				\
		}							\
	} while (0)

/*
 * Who sent the selector. backtrace(3) gives the frames; the ones inside this image, libobjc and CoreFoundation (the
 * forwarding machinery itself) are skipped, and the first frame beyond them is named by image and address, the
 * address also unslid (the shared cache's load address taken off), because every measurement of Metal on this port
 * is written in the cache's own addresses.
 */
static void
hm_caller(char *out, size_t size)
{
	void *frames[16];
	int n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));

	for (int i = 1; i < n; i++) {
		Dl_info info;
		const char *image;
		intptr_t slide = 0;

		if (dladdr(frames[i], &info) == 0 || info.dli_fname == NULL) {
			continue;
		}
		image = strrchr(info.dli_fname, '/');
		image = image != NULL ? image + 1 : info.dli_fname;
		if (strcmp(image, "HakiosMetal") == 0 || strcmp(image, "libobjc.A.dylib") == 0 ||
		    strcmp(image, "CoreFoundation") == 0 || strcmp(image, "Foundation") == 0) {
			continue;
		}
		for (uint32_t k = 0; k < _dyld_image_count(); k++) {
			if ((const void *)_dyld_get_image_header(k) == info.dli_fbase) {
				slide = _dyld_get_image_vmaddr_slide(k);
				break;
			}
		}
		snprintf(out, size, "%s%s%s at %#lx (unslid %#lx)", image, info.dli_sname != NULL ? " " : "",
			 info.dli_sname != NULL ? info.dli_sname : "", (unsigned long)(uintptr_t)frames[i],
			 (unsigned long)((uintptr_t)frames[i] - (uintptr_t)slide));
		return;
	}
	snprintf(out, size, "(no frame outside the runtime among %d)", n);
}

/*
 * One refusal line per (class, selector), then again on powers of two of that pair's count. Per pair and not per call
 * site, because one -forwardInvocation: is the call site of every refused selector of a class; and not on every call,
 * because the window server asked the earlier plug-in for one thing 862 times in a boot and the repetitions pushed
 * the rest of the log out of the loader's window.
 */
static void
hm_refusal(id self, SEL sel, const char *how)
{
	static struct {
		Class cls;
		SEL sel;
		unsigned long times;
	} seen[64];
	static unsigned nseen;
	static unsigned long beyond;
	Class cls = object_getClass(self);
	unsigned long *times = NULL;
	char caller[256];

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].cls == cls && seen[i].sel == sel) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].cls = cls;
		seen[nseen].sel = sel;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return;
	}
	hm_caller(caller, sizeof(caller));
	hm_print("refused: -[%s %s] %s; asked by %s\n", class_getName(cls), sel_getName(sel), how, caller);
	if (*times > 1) {
		hm_print("  ... and that is the %lu'th time%s\n", *times,
			 times == &beyond ? ", counting every pair past the 64 this keeps apart" : "");
	}
}

/* --- the catch-all for selectors nobody here answers -------------------------------------------------------- */

/* the type encoding a protocol (or one it adopts) declares for SEL, or NULL */
static const char *
hm_protocol_types(Protocol *protocol, SEL sel, unsigned depth)
{
	struct objc_method_description d = protocol_getMethodDescription(protocol, sel, YES, YES);
	const char *types = d.types;
	unsigned n = 0;
	Protocol *__unsafe_unretained *adopted;

	if (types == NULL) {
		d = protocol_getMethodDescription(protocol, sel, NO, YES);
		types = d.types;
	}
	if (types != NULL || depth > 8) {
		return types;
	}
	adopted = protocol_copyProtocolList(protocol, &n);
	for (unsigned i = 0; i < n && types == NULL; i++) {
		types = hm_protocol_types(adopted[i], sel, depth + 1);
	}
	free(adopted);
	return types;
}

/*
 * The signature of a selector this class does not implement but one of its protocols declares. That is what makes a
 * refusal SAFE to return from: a method returning a struct is handed a hidden pointer to the caller's buffer, one
 * returning a float is read out of d0, and only the declared encoding says which -- a guessed signature would leave
 * the caller reading what happened to be there. <MTLDeviceSPI>'s 337 encodings are in Metal.framework's metadata, so
 * they are found here; a selector of a protocol that is not in this process at all (the AGX bundle's SPIs) has no
 * signature and goes to -doesNotRecognizeSelector: instead, which raises.
 */
static NSMethodSignature *
hm_protocol_signature(Class cls, SEL sel)
{
	for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
		unsigned n = 0;
		Protocol *__unsafe_unretained *protocols = class_copyProtocolList(c, &n);
		const char *types = NULL;

		for (unsigned i = 0; i < n && types == NULL; i++) {
			types = hm_protocol_types(protocols[i], sel, 0);
		}
		free(protocols);
		if (types != NULL) {
			return [NSMethodSignature signatureWithObjCTypes:types];
		}
	}
	return nil;
}

/*
 * A setter no protocol here declares: -setX: (and -setX:y:...) of a later Metal's, sent without -respondsToSelector:.
 * iOS 26 and 27's CoreAnimation sends its command buffers and resources such setters for its accounting
 * (-setResponsibleTaskIDs:count:, -setResponsibleProcess:), and each one raised and ended backboardd at its first
 * frame. A setter returns nothing, so the one thing a guessed signature could get wrong -- where the caller reads the
 * answer from -- does not arise, and this plug-in reads none of the arguments: the signature is void and an integer
 * per argument, the call is refused out loud like any other and nothing is kept. Anything else still raises.
 */
static NSMethodSignature *
hm_setter_signature(SEL sel)
{
	const char *name = sel_getName(sel);
	char types[24] = "v@:";
	size_t args = 0;

	if (strncmp(name, "set", 3) != 0 || !(name[3] >= 'A' && name[3] <= 'Z') || name[strlen(name) - 1] != ':') {
		return nil;
	}
	for (const char *c = name; *c != '\0'; c++) {
		args += *c == ':';
	}
	if (args > sizeof(types) - 4) {
		return nil;
	}
	memset(types + 3, 'q', args);
	types[3 + args] = '\0';
	return [NSMethodSignature signatureWithObjCTypes:types];
}

/* what a selector this file does not implement is answered with: a protocol's declared signature, else a setter's */
static NSMethodSignature *
hm_signature(Class cls, SEL sel)
{
	NSMethodSignature *s = hm_protocol_signature(cls, sel);

	return s != nil ? s : hm_setter_signature(sel);
}

/* the refusal itself: the line, then zeros of the declared return width, which is what Metal's own nil-stubs return */
static void
hm_forward(id self, NSInvocation *invocation)
{
	NSMethodSignature *signature = [invocation methodSignature];
	NSUInteger length = [signature methodReturnLength];

	hm_refusal(self, [invocation selector], hm_protocol_signature(object_getClass(self), [invocation selector]) != nil
			? "is not implemented in this plug-in; it returns zeros"
			: "is a setter no protocol in this process declares (a later Metal's); what it sets is not kept");
	if (length > 0) {
		void *zero = calloc(1, length);

		if (zero != NULL) {
			[invocation setReturnValue:zero];
			free(zero);
		}
	}
}

/* The three methods every class of this file carries. -methodSignatureForSelector: asks super first so that a method
 * that exists is never forwarded; -doesNotRecognizeSelector: prints before super raises, so that the exception's
 * sentence -- which names the RECEIVER and reads exactly like a missing method -- has a line beside it that names the
 * sender. */
#define HM_REFUSES_OUT_LOUD								\
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel			\
{										\
	NSMethodSignature *s = [super methodSignatureForSelector:sel];		\
										\
	return s != nil ? s : hm_signature([self class], sel);			\
}										\
- (void)forwardInvocation:(NSInvocation *)invocation				\
{										\
	hm_forward(self, invocation);						\
}										\
- (void)doesNotRecognizeSelector:(SEL)sel					\
{										\
	hm_refusal(self, sel, "is declared by no protocol in this process and "	\
		   "implemented by nothing in its class chain; it raises");	\
	[super doesNotRecognizeSelector:sel];					\
}

/* a protocol declared on a class at runtime: the compiler put the protocol object into this image by the @protocol()
 * reference, so it exists in the process whether or not Metal's own metadata declares it (the public MTLCommandQueue,
 * for one, is declared only in the AGX bundle on this phone, which never loads here) */
static void
hm_adopt(Class cls, Protocol *protocol, const char *name)
{
	if (protocol == NULL) {
		hm_print("protocol %s is not in this process; %s cannot declare it\n", name, class_getName(cls));
		return;
	}
	if (!class_conformsToProtocol(cls, protocol) && !class_addProtocol(cls, protocol)) {
		hm_print("class_addProtocol(%s, %s) refused\n", class_getName(cls), name);
	}
}

/* an ivar of Apple's, by name, in the Metal this process runs: never an offset written down */
static Ivar
hm_ivar(const char *className, const char *ivarName)
{
	Class cls = objc_getClass(className);

	return cls != Nil ? class_getInstanceVariable(cls, ivarName) : NULL;
}

/* what the map of CoreAnimation's path mask did (hm_mask_*, ca_paths.h), for metal_fps's lines: path_blit and path_clear
 * cut (into how many rectangles), left out, drawn as they came; and how often something it cannot follow marked every
 * column, the last by which program */
static struct {
	unsigned cut, rects, left, asIs, fills;
	char fillBy[96];
} hm_paths_stat;

/* host time as Metal's CFTimeInterval reports it (seconds of mach_absolute_time) */
static double
hm_now(void)
{
	static mach_timebase_info_data_t timebase;

	if (timebase.denom == 0) {
		mach_timebase_info(&timebase);
	}
	return (double)mach_absolute_time() * timebase.numer / timebase.denom / 1e9;
}

/* --- the private base classes, by name only ---------------------------------------------------------------- */

/* The designated initialisers are the ones Apple's own driver sends to super (IOGPUMetalCommandQueue,
 * IOGPUMetalCommandEncoder, AGXA11FamilyComputePipeline), read out of the cache by the earlier work; nothing of any
 * layout is declared. */
@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
- (NSString *)label;   /* the base's own: ivar _label under _labelLock */
- (void)setLabel:(NSString *)label;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
- (NSUInteger)maxCommandBufferCount;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retained synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The render pipeline state's base (what AGXA11FamilyRenderPipeline sends to super). It answers <MTLRenderPipelineState>
 * itself: -label and -device are ivars its initialiser fills, -gpuResourceID is -gpuHandle is the resourceIndex ivar,
 * and allocatedSize, imageblockSampleLength, imageblockMemoryLengthForDimensions:, maxTotalThreadsPerThreadgroup and
 * uniqueIdentifier are nil-stubs (components/metal/tools/metal/absmeth.py over the class: 65 selectors, 5 nil-stubs, 21 ivars). The
 * initialiser asserts a non-nil _MTLDevice and a non-nil MTLRenderPipelineDescriptor (see the header) and reads six
 * properties none of which is a function or an attachment, so what is handed to it has been checked here first. */
@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/* The sampler HAS a base class (ivars _device, _label, _pixelFormat, _resourceIndex, _gpuAddress; it answers its whole
 * protocol itself), and its designated initialiser -- what AGXA11FamilySampler sends to super -- VALIDATES: it opens Metal's
 * "New Sampler State Validation" context and records "device must not be nil.", "desc must not be nil.", "desc is not a
 * MTLSamplerDescriptor.", "filter is not a valid MTLSamplerMinMagFilter." (minFilter, magFilter, mipFilter each < 3),
 * "addressMode is not a valid MTLSamplerAddressMode." (s, t, r each < 7), the border colour (< 4) and the compare function;
 * the context's end is _MTLReportFailure, which aborts the process (the frame the earlier plug-in read as
 * _MTLReportFailure.cold.1 above abort). So every one of those is checked HERE before super is given the descriptor. */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer. Name and field types are Apple's own, from the type
 * encoding MTLDeviceSPI records for -targetDeviceInfo (r^{MTLTargetDeviceArch=QI*}16@0:8); which field means what was
 * read off its readers: +0x08 pairs with 1 into a pipeline cache version, +0x10 is formatted into
 * "<pipelinelib>/pipelines.%s" and must be a C string, +0x00 is read by nothing on that path.
 */
struct MTLTargetDeviceArch {
	uint64_t target;
	uint32_t version;
	char *name;
};

_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 && __builtin_offsetof(struct MTLTargetDeviceArch, version) == 8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 16, "Metal reads the name at +0x10 and the version at +0x8");

/* Metal's buffer table has 31 entries per stage (profile 0's maxVertexBuffers); the compute encoder's is the same size */
#define HM_MAX_BUFFERS 31
/* The texture and sampler tables: 128 and 16 are what Apple's AIR modules declare for this phone (air.max_textures 128,
 * air.max_samplers 16 in every .metallib of the image) and what profile 0 gives samplers (16). hakios-metal serves the
 * first 16 texture indices (kernel.hpp: kMaxTextureSlots) and refuses a kernel declaring one beyond that by name at
 * dispatch; the encoder keeps Metal's full table so that a binding past 16 is stored, not dropped, and the dispatch says why. */
#define HM_MAX_TEXTURES 128
#define HM_MAX_SAMPLERS 16

/* --- the classes ------------------------------------------------------------------------------------------- */

@class HakiosMetalCommandQueue;
@class HakiosMetalCommandBuffer;

/* _MTLDevice answers this one itself (it sends the source to MTLCompilerService); the SDK's headers do not say so */
@interface _MTLDevice (HakiosMetalSource)
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error;
@end

/* and this one (MTLPipelineLibraryBuilder::newLibraryWithFile), reading the .pipelinelib directory */
@interface _MTLDevice (HakiosMetalPipelineLibrary)
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error;
@end

/* the capability answers -[HakiosMetalDevice supportsFamily:] and the others below pass on to Apple's own (metal_caps_log=,
 * metal_caps_deny=); declared so that the calls to super compile */
@interface _MTLDevice (HakiosMetalCaps)
- (BOOL)supportsFamily:(MTLGPUFamily)family;
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet;
- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount;
- (MTLReadWriteTextureTier)readWriteTextureSupport;
- (MTLArgumentBuffersTier)argumentBuffersSupport;
- (BOOL)supportsRaytracing;
- (BOOL)supportsFunctionPointers;
- (BOOL)supports32BitFloatFiltering;
- (BOOL)supportsBCTextureCompression;
- (BOOL)supportsPullModelInterpolation;
- (BOOL)supportsShaderBarycentricCoordinates;
- (BOOL)supportsTileShaders;
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
/* private to _MTLDevice (the symbols are in the iOS 27 cache; the SDK has only the argument buffers, ray tracing and
 * function pointer ones above): the fixed answers of hm_caps.h HM_CAPS_SELECTORS */
- (BOOL)supportsRaytracingFromRender;
- (BOOL)supportsFunctionPointersFromRender;
- (BOOL)supportsDynamicLibraries;
- (BOOL)supportsRasterOrderGroups;
- (BOOL)areRasterOrderGroupsSupported;
- (BOOL)supportsMemorylessRenderTargets;
- (BOOL)supportsLossyCompression;
- (BOOL)supportsExtendedXR10Formats;
@end

@interface HakiosMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;        /* the IOAcceleratorES service Metal handed us */
	hakios_metal_device *_gpu;               /* hakios-metal's device: the kernel's HakiosGPU client */
	struct MTLTargetDeviceArch _target;      /* answered by pointer: see -targetDeviceInfo */
	char _targetName[96];                    /* the bytes _target.name points at, inside the object */
	id _architecture;                        /* iOS 26 and later: -targetDeviceArchitecture's object, made once */
	NSString *_name;
}
- (hakios_metal_device *)hakiosDevice;
@end

@interface HakiosMetalBuffer : _MTLResource {
	HakiosMetalDevice *_device;
	hakios_metal_buffer *_buffer;
	/* a no-copy buffer's own pages and the block Metal promises to call when the buffer goes (see
	 * -newBufferWithBytesNoCopy:...) */
	void (^_deallocator)(void *, NSUInteger);
	void *_callerBytes;
	NSUInteger _callerLength;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device length:(NSUInteger)length;
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (hakios_metal_buffer *)hakiosBuffer;
- (void *)contents;
@end

/*
 * A texture: hakios-metal's, one 2D level in GPU memory of its own, laid out as the GPU reads it (linear rows of
 * -bufferBytesPerRow bytes). Metal has no _MTLTexture base class to inherit from -- Apple's chain is AGXTexture :
 * IOGPUMetalTexture : IOGPUMetalResource : _MTLResource, and IOGPU never loads here -- so the class subclasses _MTLResource
 * directly and declares <MTLTexture>, <MTLTextureSPI>, <MTLTextureImplementation> and <MTLResourceSPI> at +load, the road
 * the other classes take. Metal reads no ivar of a texture: every fact about one is asked by selector, which is why every
 * member of those protocols that has a value here answers it below and none is left to the catch-all's zeros -- a width of
 * zero, pixel format 0 (Invalid), a swizzle of four zeros (every channel reads 0) and NO to isComplete would each be
 * wrong without a word.
 */
@interface HakiosMetalTexture : _MTLResource {
	HakiosMetalDevice *_device;
	hakios_metal_texture *_texture;
	MTLTextureUsage _usage;             /* what hakios-metal was given: ShaderRead, ShaderWrite, or both */
	MTLResourceOptions _askedOptions;   /* the descriptor's, for -unfilteredResourceOptions; what was GIVEN is shared memory */
	BOOL _memoryless;                   /* asked for with MTLStorageModeMemoryless: nothing of it is kept past a pass */
	BOOL _poolable;                     /* ... and made by hakios_metal_texture_new_levels: its memory goes to hm_memoryless_give */
	unsigned _shape[5];                 /* ... its type, format, width, height and levels there */
	BOOL _allowGPUOptimizedContents;    /* the descriptor's word; the layout is linear either way */
	uint64_t _uniqueIdentifier;         /* from a counter, never 0 and never the object's address: see hm_next_resource_id */
	IOSurfaceRef _iosurface;            /* the surface whose pixels the texture's rows are (retained), NULL for one of its own */
	NSUInteger _iosurfacePlane;
	BOOL _shadow;                       /* the rows are a copy of _iosurface's, refreshed when its seed moves (see below) */
	uint32_t _shadowSeed;
	uint8_t *_shadowBase;               /* ... and, for a copy something writes, the surface's rows as the copy last took them */
	BOOL _shadowKernelWritten;          /* a kernel's dispatch stores into the copy (-hakiosKernelWritesShadow), whatever its usage says */
	os_unfair_lock _shadowLock;         /* over the _shadow* fields: the encoding thread refreshes, the completing one writes back */
	unsigned _shadowPending;            /* command buffers that draw into the copy and have not written it back */
	hakios_metal_texture *_turnedSurface; /* a framebuffer with a rotation: the surface itself, upright, that _texture is turned into */
	unsigned _turn;                     /* ... by this a6xx_rotation (the 2D engine's, probe "2D rotation") */
	HakiosMetalTexture *_parent;        /* a view: _texture is the parent's and is freed with it, not with the view... */
	BOOL _ownsView;                     /* ...unless the view names a level or slices of it: then _texture is the core's
	                                     * own view of the parent's memory (Texture::view), and is the view's to free */
	NSUInteger _parentLevel, _parentSlice;
	BOOL _swizzled;                     /* a swizzled view: _texture is the core's, read through _swizzle */
	MTLTextureSwizzleChannels _swizzle;
	void (^_deallocator)(void *, NSUInteger);   /* a no-copy texture's: its caller's bytes are given back at dealloc */
	int _ycbcr;                         /* a two-plane surface read as RGBA8 converted from it: 0 not, 1 BT.601, 2 BT.709 */
	BOOL _ycbcrFull;                    /* ... '420f' (full range) rather than '420v' (video range) */
	MTLPixelFormat _ycbcrFormat;        /* ... and the private format it was asked as (500, 540), which it answers */
	void *_deallocBytes;
	NSUInteger _deallocLength;
	MTLPixelFormat _reportedFormat;     /* metal_rt8=1: the format asked (RGBA16Float, RG16Float) of a texture stored as 8-bit unorm; 0 for the rest */
}
- (void)hakiosSetReportedFormat:(MTLPixelFormat)format;
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device texture:(hakios_metal_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage;
- (hakios_metal_texture *)hakiosTexture;
- (void)hakiosSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (void)hakiosShadow:(IOSurfaceRef)surface;
- (BOOL)hakiosIsShadow;
- (BOOL)hakiosIsTurned;
- (void)hakiosTurnInto:(hakios_metal_cb *)cb;
- (void)hakiosSetTurned:(hakios_metal_texture *)surface rotation:(unsigned)rotation;
- (void)hakiosWriteBackShadow;
- (void)hakiosKernelWritesShadow;
- (HakiosMetalTexture *)hakiosShadowRoot;
- (void)hakiosShadowPending:(int)delta;
static void hm_fps_shadow(BOOL in, double seconds);   /* metal_fps's count of the copies below */
static void hm_fps_encoded(double seconds, BOOL held);   /* metal_fps: a buffer's making to its commit */
static BOOL hm_timeline_on(void);   /* metal_fps=timeline */
static BOOL hm_touch_lat_on(void);   /* touch_lat=1 */
static BOOL hm_spike_on(void);    /* metal_spike=1: the SPIKE lines */
static BOOL hm_stamps_on(void);   /* a consumer of a buffer's made/committed times is on */
static void hm_fps_waited(double seconds);   /* metal_fps: time in -waitUntilCompleted */
static void hm_fps_drew(double seconds, unsigned cpu);   /* metal_fps: our time in a draw call */
static void hm_fps_core(double seconds);   /* metal_fps: the core's time in a draw call */
static BOOL hm_fps_on(void);                          /* metal_fps: command buffers timed pass by pass */
#define HM_CACHE_DIR  "/private/var/db/hakios-metal-cache"     /* compiled stages, kept across boots by var_store */
#define HM_CACHE_SEED "/hakios/share/hakios-metal-cache"     /* the same, baked into the image (read-only) */
static BOOL hm_gmem_on(void);                         /* metal_gmem=1: tiled rendering where a pass allows it */
static unsigned hm_dirty_groups(void);                /* metal_dirty_groups=MASK: the tracked register groups, a bit each */
static BOOL hm_full_state(void);                      /* metal_full_state=1: every draw encodes all its register state (no dirty tracking) */
static unsigned hm_binning_level(void);
static unsigned hm_gmem_tile_wfi(void);                  /* metal_gmem_tile_wfi=0: no wait for idle after each GMEM tile's stores */
static int hm_gmem_skip_empty(void);                     /* metal_gmem_skip_empty=1: no load/store blits of bins no primitive reaches */
static unsigned hm_overlap(void);                        /* metal_overlap=N: passes given to the GPU while the buffer is still encoded */
static unsigned hm_fetch_barrier(void);                  /* metal_fetch_barrier=1: lean sysmem fetch barrier */
static unsigned hm_pass_sync(void);                      /* metal_gmem_binning=1: the hardware's binning in GMEM passes */
static unsigned hm_gmem_off(void);                    /* metal_gmem_off=N: GMEM's refinements off, by bit */
static BOOL hm_kernel_skipped(const char *name);             /* the kernel skip list (a diagnostic): a compute kernel not dispatched */
- (void)hakiosShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format;
- (void)hakiosRefreshShadow;
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length;
- (unsigned)hakiosStorageKind;   /* metal_fps=timeline: 0 a surface's, else 1 + its storage mode */
- (BOOL)hakiosMemoryless;         /* asked for with MTLStorageModeMemoryless */
- (void)hakiosKeepMemoryAs:(const unsigned *)shape;   /* its memory to hm_memoryless_give at dealloc, as a texture of SHAPE */
@end

/* A command buffer's claim on a copy's write-back: pending from its making until -finish writes the copy back (its
 * completed handler) or, if the buffer is never committed, until it is let go */
@interface HakiosShadowWrite : NSObject {
	HakiosMetalTexture *_root;          /* the root texture the copy belongs to (a view's parent, up the chain), retained */
	BOOL _done;                         /* written back, or let go */
}
- (instancetype)initWithTexture:(HakiosMetalTexture *)texture;
- (void)finish;
@end

/* A sampler state: hakios-metal's four TEX_SAMP words, computed once from the descriptor, under Metal's own base class
 * (which keeps the device, the label and the pixel format and answers <MTLSamplerState> itself). The ivar names are
 * prefixed so that none can shadow the base's own _device/_label/_pixelFormat/_resourceIndex/_gpuAddress. */
/* A depth/stencil state: the descriptor's depth half as hakios-metal takes it (the compare function and the write), read
 * by this plug-in's render encoder alone. A plain object adopting <MTLDepthStencilState>: nothing in Metal's own code
 * looks inside one on this road (the encoder that binds it is ours), and _MTLDepthStencilState's initialiser is not one
 * this plug-in knows the contract of. */
/* A fence: a name for an ordering this device already keeps. Every encoder of a command buffer runs in the order it
 * was encoded and every command buffer of the queue in commit order, each dispatch and pass flushing what it wrote
 * before the next begins, so -updateFence: and -waitForFence: have nothing to add and the encoders take them as
 * no-ops. What Metal requires of the object is a device and a label. */
@interface HakiosMetalFence : NSObject <MTLFence> {
	id<MTLDevice> _device;
	NSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation HakiosMetalFence
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
	}
	return self;
}
- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
@end

/* MTLEvent and MTLSharedEvent: a 64-bit value that command buffers signal when they complete and wait for before they
 * run, and that the processor may read, set and listen to (a shared event). The GPU never touches it: this plug-in's
 * queue runs command buffers one after another, so a signal is applied when its buffer completes and a buffer that
 * waits is committed to the GPU once the value has come (HakiosMetalCommandBuffer). Values only rise, as Metal's do. One
 * class for both: an MTLEvent is a shared event no one shares. A handle for another process is not served. */
@interface HakiosMetalEvent : NSObject <MTLSharedEvent> {
	id<MTLDevice> _device;
	NSString *_label;
	uint64_t _value;                     /* under _lock */
	NSCondition *_lock;
	NSMutableArray *_listeners;          /* { value, listener, block }, under _lock */
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)hakiosSignal:(uint64_t)value;
- (BOOL)hakiosReached:(uint64_t)value;
- (void)hakiosWaitFor:(uint64_t)value;
@end

@implementation HakiosMetalEvent
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_lock = [[NSCondition alloc] init];
		_listeners = [[NSMutableArray alloc] init];
	}
	return self;
}
- (void)dealloc
{
	[_listeners release];
	[_lock release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
- (uint64_t)signaledValue
{
	uint64_t v;

	[_lock lock];
	v = _value;
	[_lock unlock];
	return v;
}
- (void)setSignaledValue:(uint64_t)value { [self hakiosSignal:value]; }

/* the value set (a completing command buffer's signal, or the processor's), the waiters woken, and every listener whose
 * value it reaches called on its own dispatch queue, once */
- (void)hakiosSignal:(uint64_t)value
{
	NSMutableArray *due = [NSMutableArray array];

	[_lock lock];
	_value = value;
	for (NSArray *l in [[_listeners copy] autorelease]) {
		if ([[l objectAtIndex:0] unsignedLongLongValue] <= value) {
			[due addObject:l];
			[_listeners removeObject:l];
		}
	}
	[_lock broadcast];
	[_lock unlock];
	for (NSArray *l in due) {
		MTLSharedEventListener *listener = [l objectAtIndex:1];
		MTLSharedEventNotificationBlock block = [l objectAtIndex:2];
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, value);
			[self release];
		});
	}
}
- (BOOL)hakiosReached:(uint64_t)value
{
	return [self signaledValue] >= value;
}
- (void)hakiosWaitFor:(uint64_t)value
{
	[_lock lock];
	while (_value < value) {
		[_lock wait];
	}
	[_lock unlock];
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	BOOL now;

	if (block == nil) {
		return;
	}
	[_lock lock];
	now = _value >= value;
	if (!now) {
		[_listeners addObject:@[ @(value), listener != nil ? (id)listener : (id)[NSNull null], [[block copy] autorelease] ]];
	}
	[_lock unlock];
	if (now) {
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
		const uint64_t v = [self signaledValue];

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, v);
			[self release];
		});
	}
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
	NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
	BOOL reached;

	[_lock lock];
	while (_value < value && [_lock waitUntilDate:until]) {
	}
	reached = _value >= value;
	[_lock unlock];
	return reached;
}
- (id)newSharedEventHandle
{
	hm_refusal(self, _cmd, "has no handle another process could open (the value lives in this process alone); it returns nil");
	return nil;
}
@end

/* A texture layout (-newTextureLayoutWithDescriptor:isHeapOrBufferBacked:): how this device wants a texture's bytes in
 * memory a client fills ahead of the texture. ImageIO's ASTCTwiddler asks for one to stage an asset catalogue's ASTC
 * image ("twiddled" into the GPU's order on an Apple GPU), and the bytes reach Metal again through
 * -newTextureWithBytesNoCopy:length:descriptor:deallocator:. Here the order is the plainest: the levels one after
 * another, each in rows of whole blocks (or pixels) packed tight -- and the no-copy texture reads exactly that, so the two
 * agree by construction. -watermark names the layout, so that bytes staged for another one are not taken for these. */
@interface HakiosMetalTextureLayout : NSObject {
	unsigned _blockW, _blockH, _bytes;   /* hakios_metal_format_block's */
	NSUInteger _width, _height, _levels;
}
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes;
@end

/* the tight layout's numbers for one level: its rows of blocks, a row's bytes, and where the level starts */
static void
hm_tight_level(NSUInteger width, NSUInteger height, NSUInteger levels, unsigned bw, unsigned bh, unsigned bytes, NSUInteger level,
	       NSUInteger *offset, NSUInteger *rowBytes, NSUInteger *rows)
{
	NSUInteger at = 0;

	for (NSUInteger l = 0; l < levels; l++) {
		const NSUInteger w = MAX(width >> l, (NSUInteger)1), h = MAX(height >> l, (NSUInteger)1);
		const NSUInteger row = (w + bw - 1) / bw * bytes, down = (h + bh - 1) / bh;

		if (l == level) {
			*offset = at;
			*rowBytes = row;
			*rows = down;
			return;
		}
		at += row * down;
	}
	*offset = at;   /* (LEVEL past the last: where the next would start, the whole size) */
	*rowBytes = 0;
	*rows = 0;
}

@implementation HakiosMetalTextureLayout
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes
{
	self = [super init];
	if (self != nil) {
		_blockW = bw;
		_blockH = bh;
		_bytes = bytes;
		_width = [descriptor width];
		_height = [descriptor height];
		_levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
	}
	return self;
}

- (NSUInteger)size
{
	NSUInteger offset, row, rows;

	hm_tight_level(_width, _height, _levels, _blockW, _blockH, _bytes, _levels, &offset, &row, &rows);
	return offset;
}

- (NSUInteger)alignment { return 64; }
- (void)initializeTextureMemory:(void *)memory { (void)memory; }   /* nothing to set up: the bytes are rows, nothing else */
- (void)finalizeTextureMemory:(void *)memory { (void)memory; }

/* "hakios-tight-v1\0": this layout's name for staged bytes to be checked against (16 bytes, ImageIO keeps them) */
struct hm_watermark { uint64_t a, b; };
- (struct hm_watermark)watermark
{
	struct hm_watermark w;

	memcpy(&w, "hakios-tight-v1", 16);
	return w;
}

/* REGION of LEVEL (slice 0, depth 1) between the caller's rows and the tight layout's, in whole blocks either way */
static BOOL
hm_layout_rows(HakiosMetalTextureLayout *l, unsigned bw, unsigned bh, unsigned bytes, NSUInteger width, NSUInteger height, NSUInteger levels,
	       NSUInteger slice, NSUInteger level, MTLRegion r, NSUInteger *at, NSUInteger *rowBytes, NSUInteger *rows, NSUInteger *pitch)
{
	NSUInteger offset, row, down;

	(void)l;
	if (slice != 0 || level >= levels || r.origin.z != 0 || r.size.depth != 1 || r.origin.x % bw != 0 || r.origin.y % bh != 0) {
		hm_print("refused: a texture layout's copy of %lux%lu at (%lu, %lu) of level %lu, slice %lu: one slice, depth 1, whole blocks\n",
			 (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)r.origin.x, (unsigned long)r.origin.y,
			 (unsigned long)level, (unsigned long)slice);
		return NO;
	}
	hm_tight_level(width, height, levels, bw, bh, bytes, level, &offset, &row, &down);
	*at = offset + r.origin.y / bh * row + r.origin.x / bw * bytes;
	*rowBytes = (r.size.width + bw - 1) / bw * bytes;
	*rows = (r.size.height + bh - 1) / bh;
	*pitch = row;
	return YES;
}

- (void)copyFromLinearBytes:(const void *)linear linearOffset:(NSUInteger)linearOffset linearBytesPerRow:(NSUInteger)linearBytesPerRow
	linearBytesPerImage:(NSUInteger)linearBytesPerImage toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
	       textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)memory + at + r * pitch, (const uint8_t *)linear + linearOffset + r * linearBytesPerRow, rowBytes);
	}
}

- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
		textureRegion:(MTLRegion)region toLinearBytes:(void *)linear linearOffset:(NSUInteger)linearOffset
	    linearBytesPerRow:(NSUInteger)linearBytesPerRow linearBytesPerImage:(NSUInteger)linearBytesPerImage
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)linear + linearOffset + r * linearBytesPerRow, (const uint8_t *)memory + at + r * pitch, rowBytes);
	}
}
@end

/* What one resource takes of a heap's budget: the share is retained by the resource (objc_setAssociatedObject), so the
 * size is held as long as the resource is, or until it becomes aliasable (-makeAliasable sets the association to nil and
 * Metal gives the space back). -dealloc gives the size back. The share retains its heap, so the heap outlives every share. */
static char hm_heap_share_key;
@class HakiosMetalHeap;
@interface HakiosHeapShare : NSObject {
	HakiosMetalHeap *_heap;
	NSUInteger _size;
}
- (instancetype)initWithHeap:(HakiosMetalHeap *)heap size:(NSUInteger)size;
- (void)hakiosCounted:(id)resource;   /* hangs the share on the resource; the caller's reference is let go here */
@end

/* A heap (MTLHeapTypeAutomatic): a budget of SIZE bytes that resources are made from. Every buffer and texture here is a
 * kernel allocation of its own, so one made from the heap is the device's own, counted against the budget until it is
 * freed or made aliasable (its HakiosHeapShare gives the size back then);
 * what a heap adds on an Apple GPU -- resources aliasing one another's memory after -makeAliasable -- is the one part a
 * resource here cannot do (its -makeAliasable says so).
 * A placement heap (MTLHeapTypePlacement) is served the same way: a resource asked for at an offset is an allocation of
 * its own, checked only to fit the heap there, and nothing aliases -- more memory than Apple's, the same contents, since
 * aliasing is for reusing memory whose old contents nobody reads. CMCapture's FigMetalAllocator makes its textures so
 * (cameracaptured's preview and photographs): refused, it had no texture, and the camera's preview stayed black. */
@interface HakiosMetalHeap : NSObject <MTLHeap> {
	id<MTLDevice> _device;
	NSString *_label;
	MTLHeapDescriptor *_descriptor;
	NSUInteger _used;                    /* bytes counted against the budget (__atomic: see -hakiosCounted:) */
}
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor;
- (void)hakiosGiveBack:(NSUInteger)size;
@end

@implementation HakiosHeapShare
- (instancetype)initWithHeap:(HakiosMetalHeap *)heap size:(NSUInteger)size
{
	self = [super init];
	if (self != nil) {
		_heap = [heap retain];
		_size = size;
	}
	return self;
}
- (void)hakiosCounted:(id)resource
{
	objc_setAssociatedObject(resource, &hm_heap_share_key, self, OBJC_ASSOCIATION_RETAIN);
	[self release];
}
- (void)dealloc
{
	[_heap hakiosGiveBack:_size];
	[_heap release];
	[super dealloc];
}
@end

/* An argument encoder (MTLArgumentEncoder) over the layout the AIR front end reads back (nir_air.h, air_argbuf): eight
 * bytes a member, an array member eight bytes an element, the members in order of their [[id(n)]] -- a buffer's GPU
 * address plus its offset, a texture's or sampler's gpuResourceID. A draw or dispatch reads those words when it is
 * recorded (hakios-metal's bindArgumentBuffers) and binds what they name. What this layout cannot hold -- inlined
 * constant data, nested argument buffers, indirect command buffers -- is refused by name where it is asked for. */
@interface HakiosMetalArgumentEncoder : NSObject {
	id<MTLDevice> _device;
	NSString *_label;
	NSUInteger _count;
	NSUInteger *_ids, *_offsets, *_lengths;   /* by position, sorted by id: the member's id, byte offset, array length */
	NSUInteger _length;
	id _buffer;
	NSUInteger _base;
	char _source[96];                         /* where the layout came from, for a refusal to say */
}
- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments;
- (void)hakiosSetSource:(const char *)source;
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count;
@end

@implementation HakiosMetalArgumentEncoder
HM_REFUSES_OUT_LOUD

+ (void)load
{
	hm_adopt(self, @protocol(MTLArgumentEncoder), "MTLArgumentEncoder");
}

- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments
{
	self = [super init];
	if (self == nil) return nil;
	NSArray *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
		return [a index] < [b index] ? NSOrderedAscending : [a index] > [b index] ? NSOrderedDescending : NSOrderedSame;
	}];
	_device = [device retain];
	_count = [sorted count];
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	for (NSUInteger i = 0; i < _count; i++) {
		MTLArgumentDescriptor *d = sorted[i];
		_ids[i] = [d index];
		_offsets[i] = _length;
		_lengths[i] = [d arrayLength] != 0 ? [d arrayLength] : 1;
		_length += 8 * _lengths[i];
	}
	return self;
}

/* a function's set as its metadata lays it out (hakios_metal_argument_buffer_layout): each member at its own offset,
 * one element each -- the front end reads an array member as members of their own -- and the set eight bytes a member */
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_lengths[i] = 1;
		_length = MAX(_length, (NSUInteger)offsets[i] + 8);
	}
	return self;
}

- (void)dealloc
{
	free(_ids);
	free(_offsets);
	free(_lengths);
	[_buffer release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (void)hakiosSetSource:(const char *)source { snprintf(_source, sizeof(_source), "%s", source); }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return 8; }

- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	[buffer retain];
	[_buffer release];
	_buffer = buffer;
	_base = offset;
}

- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement
{
	[self setArgumentBuffer:buffer offset:startOffset + arrayElement * _length];
}

/* the eight bytes of member ID's element ELEMENT in the buffer set above, or NULL (said once) */
- (uint64_t *)hakiosSlot:(NSUInteger)index element:(NSUInteger)element
{
	if (_buffer == nil) {
		HM_ONCE("an argument encoder was given a member before an argument buffer; nothing is written\n");
		return NULL;
	}
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i]) {
			const NSUInteger at = _base + _offsets[i] + 8 * (index - _ids[i] + element);
			if (at + 8 > [(id<MTLBuffer>)_buffer length]) return NULL;
			return (uint64_t *)((uint8_t *)[(id<MTLBuffer>)_buffer contents] + at);
		}
	}
	{
		/* which encoder: where its layout came from and the ids it has, so that a member missing from it is told from a
		 * member missing from the function's own set */
		char ids[160] = "";
		size_t n = 0;

		for (NSUInteger i = 0; i < _count && n < sizeof(ids); i++) {
			n += (size_t)snprintf(ids + n, sizeof(ids) - n, "%s%lu", i ? "," : "", (unsigned long)_ids[i]);
		}
		hm_print("refused: an argument encoder's member %lu, which its layout has not got (ids %s, from %s); nothing is written\n",
			 (unsigned long)index, ids, _source[0] ? _source : "a descriptor array");
	}
	return NULL;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = buffer != nil ? [(id<MTLBuffer>)buffer gpuAddress] + offset : 0;
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = texture != nil ? [(id<MTLTexture>)texture gpuResourceID]._impl : 0;
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = sampler != nil ? [(id<MTLSamplerState>)sampler gpuResourceID]._impl : 0;
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void *)constantDataAtIndex:(NSUInteger)index
{
	hm_print("refused: -[MTLArgumentEncoder constantDataAtIndex:%lu]: inlined constant data has no place in the eight-bytes-a-member "
		 "layout; it returns NULL\n", (unsigned long)index);
	return NULL;
}

- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	hm_print("refused: a nested argument encoder (member %lu): argument buffers inside argument buffers are not served; it returns nil\n",
		 (unsigned long)index);
	return nil;
}
@end

/* the types whose slices Metal numbers as layers (a 2D or 1D array's, a cube's or cube array's faces): copied a layer
 * at a time by the core's slice copy, Z the slice */
static BOOL
hm_layered(unsigned type)
{
	return type == MTLTextureType2DArray || type == MTLTextureTypeCube || type == MTLTextureType1DArray || type == MTLTextureTypeCubeArray;
}

@implementation HakiosMetalHeap
/* MPS asks a heap Apple's SPI (-protectionOptions first, which raised and took mediaserverd down once heaps were sized
 * and made): what MTLHeapSPI declares is answered or named by the forwarding below, never an unrecognized selector */
HM_REFUSES_OUT_LOUD

- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor
{
	if (objc_getProtocol("MTLHeapSPI") != NULL) {
		hm_adopt([self class], objc_getProtocol("MTLHeapSPI"), "MTLHeapSPI");
	}
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_descriptor = [descriptor copy];
	}
	return self;
}
- (void)dealloc
{
	[_descriptor release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (MTLStorageMode)storageMode { return [_descriptor storageMode]; }
- (MTLCPUCacheMode)cpuCacheMode { return [_descriptor cpuCacheMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_descriptor hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_descriptor resourceOptions]; }
- (MTLHeapType)type { return [_descriptor type]; }
- (NSUInteger)protectionOptions { return 0; }   /* no protected memory on this port, as a texture answers */
- (NSUInteger)size { return [_descriptor size]; }
- (NSUInteger)usedSize { return __atomic_load_n(&_used, __ATOMIC_ACQUIRE); }
- (NSUInteger)currentAllocatedSize { return [_descriptor size]; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	const NSUInteger used = __atomic_load_n(&_used, __ATOMIC_ACQUIRE);

	(void)alignment;
	return [_descriptor size] > used ? [_descriptor size] - used : 0;
}
- (void)hakiosGiveBack:(NSUInteger)size
{
	__atomic_sub_fetch(&_used, size, __ATOMIC_ACQ_REL);
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }

/* a resource from the budget: the device's own allocation, refused (nil) when it would overrun the heap, as Metal's is */
- (id)hakiosCounted:(id)resource
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	/* added first, so that two threads cannot both pass the test; taken off again when it overruns */
	if (__atomic_add_fetch(&_used, size, __ATOMIC_ACQ_REL) > [_descriptor size]) {
		__atomic_sub_fetch(&_used, size, __ATOMIC_ACQ_REL);
		[resource release];
		return nil;
	}
	[[[HakiosHeapShare alloc] initWithHeap:self size:size] hakiosCounted:resource];
	return resource;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	return [self hakiosCounted:[_device newBufferWithLength:length options:options]];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return [self hakiosCounted:[_device newTextureWithDescriptor:descriptor]];
}
/* a resource at an offset of a placement heap: its own allocation, refused (nil) only where it would not fit the heap there */
- (id)hakiosPlaced:(id)resource offset:(NSUInteger)offset
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	if ([_descriptor type] != MTLHeapTypePlacement || offset > [_descriptor size] || size > [_descriptor size] - offset) {
		hm_print("refused: a resource of %lu bytes at offset %lu of a %s heap of %lu bytes; it returns nil\n", (unsigned long)size,
			 (unsigned long)offset, [_descriptor type] == MTLHeapTypePlacement ? "placement" : "non-placement",
			 (unsigned long)[_descriptor size]);
		[resource release];
		return nil;
	}
	HM_ONCE("a placement heap's resource: an allocation of its own, at no offset of a shared one (nothing aliases)\n");
	return resource;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
	return [self hakiosPlaced:[_device newBufferWithLength:length options:options] offset:offset];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	return [self hakiosPlaced:[_device newTextureWithDescriptor:descriptor] offset:offset];
}
/* acceleration structures belong to ray tracing, which this GPU's path does not have (the device has none either) */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d { (void)d; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset { (void)size; (void)offset; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset
{
	(void)d; (void)offset;
	return [self hakiosNoRayTracing];
}
- (id)hakiosNoRayTracing
{
	hm_print("refused: an acceleration structure from a heap: no ray tracing on this GPU's path; it returns nil\n");
	return nil;
}
@end

@interface HakiosMetalDepthStencilState : NSObject <MTLDepthStencilState> {
	id<MTLDevice> _device;
	NSString *_label;
	unsigned _compare;
	BOOL _write;
	BOOL _stencil;
	struct hakios_metal_stencil_face _front, _back;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (unsigned)hakiosDepthCompare;
- (BOOL)hakiosDepthWrite;
- (BOOL)hakiosStencil;
- (const struct hakios_metal_stencil_face *)hakiosStencilFront;
- (const struct hakios_metal_stencil_face *)hakiosStencilBack;
@end

@interface HakiosMetalSamplerState : _MTLSamplerState {
	hakios_metal_sampler *_hakiosSampler;
	uint64_t _hakiosUniqueIdentifier;   /* -[_MTLSamplerState uniqueIdentifier] is a nil-stub, and gpuResourceID is built on it */
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device sampler:(hakios_metal_sampler *)sampler
			  descriptor:(MTLSamplerDescriptor *)descriptor;
- (hakios_metal_sampler *)hakiosSampler;
@end

@interface HakiosMetalComputePipelineState : _MTLComputePipelineState {
	HakiosMetalDevice *_device;
	hakios_metal_kernel *_kernel;
	NSString *_label;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device kernel:(hakios_metal_kernel *)kernel descriptor:(id)descriptor;
- (hakios_metal_kernel *)hakiosKernel;
@end

/* A render pipeline state: a vertex and a fragment function compiled and linked by hakios-metal for one colour
 * attachment (hakios_metal_program), under Metal's own base class. The ivar names are prefixed so that none shadows the
 * base's _device and _label, which its designated initialiser fills from the descriptor. */
@interface HakiosMetalRenderPipelineState : _MTLRenderPipelineState {
	HakiosMetalDevice *_hakiosDevice;
	hakios_metal_program *_program;
	uint64_t _hakiosUniqueIdentifier;   /* the base's uniqueIdentifier is a nil-stub; see the sampler */
	/* an uber shader's specialisations (hakiosProgramFor:): its fragment bitcode and constants, the constant buffer
	 * whose bytes choose its path, and the programs compiled for each content seen (NSNull while one compiles) */
	NSData *_fsAir;
	hakios_metal_constant _fsConstants[64];
	unsigned _fsConstantCount;
	int _specBinding;
	unsigned _specLength;
	NSMutableDictionary *_specialised;
	BOOL _specCapSaid;            /* (metal_fps: the line about its 64 contents said) */
	/* which of those bytes choose the path (hakios_metal_function_control_bytes, once: 1 each), when known; the rest --
	 * colours, opacities, sizes, which change every frame of an animation -- are read by the specialised program as by
	 * the uber shader, and a specialisation is one for each content of the bytes that choose */
	uint8_t _specFold[256];
	BOOL _specFoldKnown, _specFoldAsked;
	/* what it is to CoreAnimation's path renderer (ca_paths.h): CA_PATH_NONE for every other pipeline */
	unsigned _pathRole, _pathShift;
	BOOL _pathKeepsOnZero;   /* path_blit: its colour times a coverage of 0 leaves the attachments as they were */
	BOOL _pathZeroes;        /* path_blit, path_clear: it writes the mask, unblended: 0 wherever it draws */
	unsigned _colorWrites;   /* the colour attachments it writes (hakios_metal_program_color_writes) */
	/* function pointers (hm_fnptr.inc), kept only when supportsFunctionPointersFromRender is answered YES: the functions
	 * it links, in the order of the handles (the k-th is handle k + 1), the additional binary functions among them that
	 * it was made with, and a copy of the descriptor it was made from, for a pipeline derived from it */
	NSArray *_hakiosLinked;
	NSArray *_hakiosAdditional;
	MTLRenderPipelineDescriptor *_hakiosDescriptor;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device program:(hakios_metal_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (hakios_metal_program *)hakiosProgram;
- (unsigned)hakiosPathRole;
- (unsigned)hakiosPathShift;
- (BOOL)hakiosPathKeepsOnZero;
- (BOOL)hakiosPathZeroes;
- (unsigned)hakiosColorWrites;
- (void)hakiosKeepFragment:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count;
- (hakios_metal_program *)hakiosProgramFor:(hakios_metal_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count;
- (BOOL)hakiosCanSpecialise;
@end

/* function pointers from render (hm_fnptr.inc): what the pipeline keeps of the functions it links, and the three methods of
 * Metal 3 (iOS 17) that make visible function tables and handles on a render pipeline state. The descriptor, the
 * additional-binary-function descriptor and the stage are not in iOS 16.5's headers, so they are typed as what they are
 * to the ABI: objects, and an unsigned. */
static BOOL hm_fnptr_render_on(void);
@interface HakiosMetalRenderPipelineState (HakiosFnPtr)
- (void)hakiosKeepLinked:(NSArray *)order additional:(NSArray *)additional descriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (id)functionHandleWithFunction:(id)function stage:(NSUInteger)stage;
- (id)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(NSUInteger)stage;
- (id)newRenderPipelineStateWithAdditionalBinaryFunctions:(id)functions error:(NSError **)error;
@end
@interface HakiosMetalDevice (HakiosFnPtr)
- (id)hakiosRenderPipelineTimed:(MTLRenderPipelineDescriptor *)descriptor additional:(NSArray *)additional error:(NSError **)error;
- (id)hakiosRefuse:(NSError **)error what:(const char *)what why:(NSString *)why;
@end

@interface HakiosMetalCommandQueue : _MTLCommandQueue {
	HakiosMetalDevice *_device;
	hakios_metal_queue *_queue;
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;       /* only where Apple's own ivar is missing */
	dispatch_queue_t _deferred;              /* commits held for an event, in commit order; made on the first one */
	long _deferring;                         /* commits on _deferred not yet made (atomic) */
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor;
- (hakios_metal_queue *)hakiosQueue;
- (dispatch_queue_t)hakiosCompletionQueue;
- (BOOL)hakiosDeferring;
- (void)hakiosDefer:(dispatch_block_t)commit;
@end

@interface HakiosMetalCommandBuffer : _MTLCommandBuffer {
	HakiosMetalCommandQueue *_queue;
	hakios_metal_cb *_cb;
	NSMutableArray *_scheduled, *_completed; /* handler blocks, copied to the heap */
	NSError *_error;
	BOOL _committed;
	BOOL _ioTarget;                     /* a pass of it renders into an IOSurface-backed texture (metal_prewarm: the window server's queues) */
	BOOL _completedTaken;                    /* (under @synchronized) hakiosCompletedNow has taken _completed: a handler now is run at once */
	BOOL _schedLater, _schedDone;            /* (under @synchronized) metal_async_submit: the scheduled stage comes from the submitter; it has */
	BOOL _schedDelivered, _completeWaiting;  /* (under @synchronized) ...its handlers have all run; the completion came first and waits for that */
	dispatch_semaphore_t _schedSem;          /* signalled (and passed on) when the scheduled handlers have run: -waitUntilScheduled */
	BOOL _owesSlot;                          /* holds one of the queue's maxCommandBufferCount slots */
	double _committedAt;                     /* host seconds, for the GPU times Metal reports */
	double _createdAt;                       /* ...and when it was made: metal_fps's encoding time */
	unsigned long long _madePipeNs, _committedPipeNs;      /* metal_spike=1: the process's pipeline-build time and surface copies, as they */
	unsigned _madeShadows, _committedShadows;              /* were when it was made and at its commit (snapshots: nothing is reset) */
	NSUInteger _protectionOptions;
	NSMutableArray *_signals, *_waits;       /* { HakiosMetalEvent, value }: applied at completion / met before the GPU sees it */
	BOOL _waitsAfterSignal;                  /* a wait encoded after a signal: the signal comes only when all is done, so the two may wait for each other for ever */
	dispatch_semaphore_t _sent;              /* a held commit: signalled once it has reached the GPU */
	NSMutableArray *_turned;                 /* HakiosMetalTexture: turned framebuffers drawn here, copied into their surfaces at commit */
	NSMutableArray *_shadowRoots;            /* HakiosMetalTexture: the shadow roots written here, each one write-back claimed once */
	NSMutableArray *_arenas;                 /* HakiosMetalBuffer: the arenas its encoders' small bytes are in (hm_arena_*) */
	NSUInteger _arenaUsed;                   /* ...of the last of them */
	NSMutableArray *_glyphPasses;            /* metal_glyphdump: the glyph-chain passes recorded (HMGlyphPass); nil when off or not claimed */
	unsigned _glyphSerial;                   /* ...this buffer's number among the claimed (0: not claimed, ~0: refused by the budget) */
}
- (void)hakiosGlyphPass:(const struct hakios_metal_render_pass *)pass progs:(unsigned)progs;
- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue;
- (HakiosMetalBuffer *)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)hakiosTurnAtCommit:(id)texture;
- (BOOL)hakiosClaimShadowRoot:(id)root;
- (hakios_metal_cb *)hakiosCommandBuffer;
- (double)hakiosCreatedAt;
- (void)hakiosSpikeAt:(double)now;
- (void)hakiosScheduledNow;
- (void)hakiosScheduledSubmitted;
- (BOOL)hakiosDeferCompleted;
- (BOOL)hakiosCommitToCore;
@end

/* A parallel render encoder: one pass whose draws come from several sub-encoders, filled on any thread in any order and
 * run in the order they were made. Each records into a core command buffer of its own; -endEncoding appends them to
 * this command buffer in that order (hakios_metal_cb_append). The first takes the pass's load actions and the rest load
 * what came before; every one stores, and the pass's resolves run once at the end, over the whole of it. */
@interface HakiosMetalParallelRenderCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	struct hakios_metal_render_pass _pass;
	HakiosMetalTexture *_colorTexture;
	MTLRenderPassDescriptor *_descriptor;       /* copied: its resolves are read at -endEncoding */
	NSMutableArray *_subs;                      /* NSValue (pointer) of each sub-encoder's hakios_metal_cb, in creation order */
	NSLock *_lock;
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture descriptor:(MTLRenderPassDescriptor *)descriptor;
@end

@interface HakiosMetalBlitCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

@interface HakiosMetalComputeCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained, as above */
	HakiosMetalComputePipelineState *_pipeline;
	HakiosMetalBuffer *_buffers[HM_MAX_BUFFERS];
	uint64_t _offsets[HM_MAX_BUFFERS];
	unsigned _highest;                          /* one past the highest index bound */
	HakiosMetalTexture *_textures[HM_MAX_TEXTURES];         /* by Metal texture index: a sampled texture or an image, the kernel decides */
	unsigned _highestTexture;
	HakiosMetalSamplerState *_samplers[HM_MAX_SAMPLERS];    /* by Metal sampler index */
	unsigned _highestSampler;
	NSMutableArray *_scratch;                   /* the buffers -setBytes: made, alive until -endEncoding */
	NSUInteger _threadgroupLength;              /* setThreadgroupMemoryLength: at index 0, given to each dispatch */
	NSUInteger _imageblockWidth;                /* setImageblockWidth:height: (0 = never set): the tile of a kernel's explicit imageblock, which covers its group (the group's x by y when never set) */
	NSUInteger _imageblockHeight;
	char _refused[160];                         /* a binding this encoder could not take: the dispatch is failed by it */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

/* sdfdump 3's record of a pass (hm_sd3_note): its draws that matched the SDF chain's candidates, the first HM_SD3_DRAWS kept */
#define HM_SD3_PASSES 8          /* passes of the owning command buffer read back */
#define HM_SD3_DRAWS 4           /* draws of a pass recorded (matched counts all of them) */
#define HM_SD3_TEXS 8            /* fragment texture slots of a draw recorded */
struct hm_sd3_draw {
	char prog[96];                                  /* the pipeline's name */
	unsigned primitive, count, instances;
	struct hakios_metal_viewport vp;
	struct hakios_metal_scissor sc;
	unsigned texs;                                  /* the highest fragment texture index bound, plus one, up to HM_SD3_TEXS */
	unsigned tf[HM_SD3_TEXS], tw[HM_SD3_TEXS], th[HM_SD3_TEXS];
	uint64_t tp[HM_SD3_TEXS];                       /* bytes per row */
	unsigned constLen;                              /* bytes of fragment buffer 0 from its offset, up to 64 */
	uint8_t consts[64];
};
struct hm_sd3_pass {
	unsigned serial;                                /* 1 and up: the pass's claim (hm_sd3_claim); 0 when it has none */
	unsigned matched;                               /* candidate draws of the pass, recorded or not */
	struct hm_sd3_draw d[HM_SD3_DRAWS];
};

/*
 * The render encoder: one colour attachment read off the pass descriptor at creation (Metal reads nothing of it
 * afterwards), the pipeline, viewport, scissor and per-stage buffer tables stored as the compute encoder stores its
 * bindings, and each -drawPrimitives: one whole pass of hakios-metal's (begin, state, draw, end: hakios_metal_cb_draw).
 * No _MTLRenderCommandEncoder exists to inherit from; the base is _MTLCommandEncoder, as for the compute encoder.
 */
@interface HakiosMetalRenderCommandEncoder : _MTLCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the base class retains it until -endEncoding */
	hakios_metal_cb *_sub;                      /* a parallel encoder's sub-encoder: its own core command buffer, which
	                                             * the parallel encoder appends in creation order; NULL otherwise */
	HakiosMetalTexture *_colorTexture;          /* colour attachment 0, retained until the encoder goes */
	HakiosMetalTexture *_resolveFrom[8], *_resolveTo[8];   /* each colour attachment's samples and its resolveTexture, retained */
	unsigned _resolveLevel[8];
	BOOL _resolving[8];                         /* the store action resolves (2, 3, or Unknown with a resolveTexture): at -endEncoding */
	struct hakios_metal_render_pass _pass;      /* its hakios texture, load and store actions, clear colour */
	HakiosMetalRenderPipelineState *_pipeline;
	struct hakios_metal_viewport _viewport;
	struct hakios_metal_scissor _scissor;
	BOOL _hasViewport, _hasScissor;             /* unset: hakios-metal takes the whole attachment (NULL) */
	id _indirectArgs;                           /* the next draw is indirect: its words at _indirectOffset of this buffer */
	NSUInteger _indirectOffset;
	HakiosMetalBuffer *_vsBuffers[HM_MAX_BUFFERS];
	HakiosMetalBuffer *_fsBuffers[HM_MAX_BUFFERS];
	uint64_t _vsOffsets[HM_MAX_BUFFERS], _fsOffsets[HM_MAX_BUFFERS];
	unsigned _vsHighest, _fsHighest;            /* one past the highest index bound, per stage */
	HakiosMetalTexture *_fsTextures[HM_MAX_TEXTURES];         /* the fragment stage's [[texture(n)]], retained */
	HakiosMetalSamplerState *_fsSamplers[HM_MAX_SAMPLERS];    /* ... and [[sampler(n)]] */
	unsigned _fsHighestTexture, _fsHighestSampler;
	HakiosMetalTexture *_vsTextures[HM_MAX_TEXTURES];         /* the vertex stage's, the same way */
	HakiosMetalSamplerState *_vsSamplers[HM_MAX_SAMPLERS];
	unsigned _vsHighestTexture, _vsHighestSampler;
	BOOL _vsTexDirty;                           /* vertex textures/samplers changed since they were last synced to the core */
	NSMutableArray *_scratch;                   /* the buffers -setVertexBytes:/-setFragmentBytes: made */
	MTLWinding _frontFacingWinding;             /* -setFrontFacingWinding:'s, also in _pass.winding for the draws */
	char _refused[160];                         /* a binding or state this encoder could not take: the next draw is failed by it */
	NSMutableIndexSet *_visibilityCounted;      /* the result words (offset / 8) a draw of this encoder has counted into */
	struct ca_paths_map _mask;                  /* CoreAnimation's path mask: each band's columns where it may not be 0 */
	BOOL _inPathDraw;                           /* -hakiosPathDraw: is drawing (its draw is not judged again) */
	unsigned _glyphProgs;                       /* metal_glyphdump: the glyph-chain pipelines this pass drew (hm_gd_chain_bits) */
	HakiosMetalTexture *_sdfTexture;            /* metal_sdfdump: the glass SDF texture (fragment texture 4) a draw of this pass sampled, retained */
	unsigned _sdfSerial;                        /* ...its claim (hm_sd_claim): 0 when this pass has none */
	struct hm_sd3_pass _sd3;                    /* sdfdump 3: the chain's candidate draws of this pass (hm_sd3_note), zero when none */
	HakiosMetalTexture *_sd3Input;              /* sdfdump 3: fragment texture 3 of the pass's first candidate draw, retained (read back for an SDF producer) */
}
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture;
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture sub:(hakios_metal_cb *)sub;
- (void)hakiosTakeResolves:(MTLRenderPassDescriptor *)descriptor;
@end

/* ============================================================================================================
 * The device
 * ============================================================================================================ */

/* boot-arg metal_dump=refused (a diagnostic, beside metal_dump=FNV): the bitcode of each function in a pipeline the
 * compiler refused, into the log in hex, labelled, for the host's front end to take apart. What it prints is the
 * system's code: it stays in the log. metal_dump=refused:NAME[,NAME...] dumps those functions alone -- a process
 * refusing a dozen pipelines at once overruns the console ring, and a module with lines missing cannot be read back.
 * metal_dump=fn:NAME[,NAME...] dumps those functions when a pipeline is made of them though nothing was refused, with
 * the function constants they were specialised by: a pipeline that compiles and draws the wrong thing (VideoToolbox's
 * converter over the live wallpaper's frames) is read the same way. */
/* What a draw, dispatch or copy this device refuses does to its command buffer. Apple's driver validates nothing and runs
 * a frame whatever is wrong in it, so by default the refused piece of work is left out -- said, as every refusal is --
 * and the rest of the buffer runs: Resident Evil 4 has, every frame, one dispatch this does not serve yet, and failing
 * the buffer for it showed nothing at all. Boot-arg metal_strict ends the buffer in error instead, as the plug-in
 * always did: what to boot with to find the first refusal of a frame; and HAKIOS_METAL_STRICT=1 in a process's
 * environment, read at each command buffer, for the tests whose refusals are checked by the buffer's error. */
static BOOL
hm_strict(void)
{
	static int strict = -1;
	const char *env = getenv("HAKIOS_METAL_STRICT");

	if (env != NULL) {
		return strcmp(env, "1") == 0;
	}
	if (strict < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		strict = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_strict") != NULL;
	}
	return strict != 0;
}

/*
 * CoreAnimation's shaders, chosen (hakios): this image is the iPhone X's, whose QuartzCore carries no default.metallib
 * of its functions -- only default.pipelinelib, a library of pipelines precompiled for Apple's GPU. Its "functions"
 * file holds every pipeline's functions all the same, as AIR: 451 single-function metallibs, the four uber shaders
 * (fixed_vert_lph_gen, fixed_vert_lph_spc, fixed_frag_lph_cpf, fixed_frag_lph_cph) each already specialised for one
 * set of CoreAnimation's constants, and pipelines.desc names them: its section 1 the label of each (in the order of the
 * functions file, "com.apple.coreanimation.frag.A2Xghfc"), its section 7 each pipeline's label with the labels of its
 * two functions. The window server is handed a default.metallib of one variant of each uber shader (ca_metallib=,
 * the kernel's inject.c); here, when a pipeline is made of one of them, the variant its label names is the one
 * compiled -- by the function's own label, or by the pipeline's (draw label -> vertex and fragment labels).
 */
#define HM_CA_PIPELINELIB "/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib"
static NSData *hm_ca_functions;                 /* the functions file, mapped */
static NSMutableDictionary *hm_ca_variants;     /* function label -> NSData of its module (the 0x0B17C0DE wrapper) */
static NSMutableDictionary *hm_ca_pipelines;    /* draw label -> @[vertex label, fragment label] */
static NSMutableDictionary *hm_ca_frag_vert;    /* fragment label -> the vertex label every pipeline of it has */

static NSData *
hm_ca_module(const uint8_t *lib, size_t size)
{
	uint64_t funcs, bc;
	uint32_t entry;

	/* the one function's bitcode: the bitcode section at +0x48 plus the function's OFFT, MDSZ long */
	if (size < 0x58 || memcmp(lib, "MTLB", 4) != 0) {
		return nil;
	}
	memcpy(&funcs, lib + 0x18, 8);
	memcpy(&bc, lib + 0x48, 8);
	if (funcs + 8 > size) {
		return nil;
	}
	memcpy(&entry, lib + funcs + 4, 4);
	for (uint64_t q = funcs + 8, end = funcs + 4 + entry, offt = ~0ull, mdsz = 0; q + 6 <= end && q + 6 <= size;) {
		uint16_t len;

		if (memcmp(lib + q, "ENDT", 4) == 0) {
			break;
		}
		memcpy(&len, lib + q + 4, 2);
		if (memcmp(lib + q, "OFFT", 4) == 0 && len == 24 && q + 6 + 24 <= size) {
			memcpy(&offt, lib + q + 6 + 16, 8);
		} else if (memcmp(lib + q, "MDSZ", 4) == 0 && len == 8 && q + 6 + 8 <= size) {
			memcpy(&mdsz, lib + q + 6, 8);
		}
		q += 6 + len;
		if ((offt != ~0ull && mdsz != 0) && bc + offt + mdsz <= size) {
			return [NSData dataWithBytes:lib + bc + offt length:(NSUInteger)mdsz];
		}
	}
	return nil;
}

static void
hm_ca_load(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSData *desc = [NSData dataWithContentsOfFile:@HM_CA_PIPELINELIB "/pipelines.desc"];
		const uint8_t *d = [desc bytes], *f;
		size_t dn = [desc length], fn, at = 0;
		uint32_t sections, off[16], n;
		NSMutableArray *labels = [NSMutableArray array];

		hm_ca_functions = [[NSData alloc] initWithContentsOfFile:@HM_CA_PIPELINELIB "/functions"
								 options:NSDataReadingMappedIfSafe error:NULL];
		hm_ca_variants = [[NSMutableDictionary alloc] init];
		hm_ca_pipelines = [[NSMutableDictionary alloc] init];
		hm_ca_frag_vert = [[NSMutableDictionary alloc] init];
		if (desc == nil || hm_ca_functions == nil || dn < 8) {
			hm_print("CoreAnimation's pipeline library is not at " HM_CA_PIPELINELIB ": no variants to choose from\n");
			return;
		}
		memcpy(&sections, d, 4);
		if (sections > 16 || 4 + 4 * sections > dn) {
			return;
		}
		memcpy(off, d + 4, 4 * sections);
		/* section 1: the functions' labels, in the order of the functions file */
		if (sections > 7 && off[1] + 4 <= dn) {
			memcpy(&n, d + off[1], 4);
			for (uint32_t i = 0; i < n && off[1] + 8 + 4 * i <= dn; i++) {
				uint32_t r;

				memcpy(&r, d + off[1] + 4 + 4 * i, 4);
				if (off[1] + r + 16 < dn) {
					const char *label = (const char *)d + off[1] + r + 16;

					[labels addObject:[NSString stringWithUTF8String:strnlen(label, dn - off[1] - r - 16) < 200 ? label : ""]];
				}
			}
		}
		/* the functions file: the metallibs one after the other, in that order */
		f = [hm_ca_functions bytes];
		fn = [hm_ca_functions length];
		for (NSUInteger i = 0; i < [labels count]; i++) {
			const uint8_t *m = at < fn ? memmem(f + at, fn - at, "MTLB", 4) : NULL;
			uint64_t total;
			NSData *module;

			if (m == NULL || (size_t)(m - f) + 0x18 > fn) {
				break;
			}
			memcpy(&total, m + 0x10, 8);
			if ((size_t)(m - f) + total > fn) {
				break;
			}
			if ((module = hm_ca_module(m, (size_t)total)) != nil) {
				hm_ca_variants[labels[i]] = module;
			}
			at = (size_t)(m - f) + (size_t)total;
		}
		/* section 7: each pipeline's label with its functions' (draw, vert, frag), as strings in its entry */
		if (sections > 8 && off[7] + 4 <= dn) {
			memcpy(&n, d + off[7], 4);
			for (uint32_t i = 0; i < n && off[7] + 8 + 4 * i <= dn; i++) {
				uint32_t r, next = i + 1 < n ? 0 : off[8] - off[7];
				NSString *draw = nil, *vert = nil, *frag = nil;

				memcpy(&r, d + off[7] + 4 + 4 * i, 4);
				if (i + 1 < n) {
					memcpy(&next, d + off[7] + 4 + 4 * (i + 1), 4);
				}
				for (uint32_t q = r; q + 24 < next && off[7] + q + 24 < dn; q++) {
					const char *s = (const char *)d + off[7] + q;

					if (strncmp(s, "com.apple.coreanimation.", 24) != 0) {
						continue;
					}
					NSString *label = [NSString stringWithUTF8String:s];
					if ([label hasPrefix:@"com.apple.coreanimation.draw."]) draw = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.vert."]) vert = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.frag."]) frag = label;
					q += (uint32_t)strlen(s);
				}
				if (draw != nil && vert != nil) {
					hm_ca_pipelines[draw] = frag != nil ? @[vert, frag] : @[vert];
					if (frag != nil) hm_ca_frag_vert[frag] = vert;
				}
			}
		}
		hm_print("CoreAnimation's shaders: %lu labelled variants of its uber shaders, %lu pipelines (" HM_CA_PIPELINELIB ")\n",
			 (unsigned long)[hm_ca_variants count], (unsigned long)[hm_ca_pipelines count]);
	});
}

/*
 * The nearest variant to a fragment function the library does not have. CoreAnimation makes pipelines at run time that no
 * precompiled one is: TimgA2S1Xhf_Ixrg (an opaque image, for a compositing filter, the default wallpaper's head) or
 * TimgBdsoA2Xhfn_Isrc (darkenSourceOver, the status bar's legibility gradient). Compiled from the one variant the window server's
 * library holds, those drew something else altogether: the head nothing, the gradient solid white (4 November).
 * A label is T(what is sampled) B(the blend) A(the varyings) S(a second sampler) X(flags)_(the inputs): what is sampled, the blend
 * and the varyings must be the same, or it is another program. Then the fewest inputs changed, and a flag left out (a feature the
 * program did not ask for is not fed) before a flag added. What the letters mean is read from the labels, not from a document.
 */
static NSString *
hm_ca_nearest(NSString *frag)
{
	static NSMutableDictionary *told;
	static NSRegularExpression *form;
	static NSString *const prefix = @"com.apple.coreanimation.frag.";
	NSString *best = nil;
	NSInteger bestCost = NSIntegerMax;

	if (![frag hasPrefix:prefix]) {
		return nil;
	}
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		form = [[NSRegularExpression alloc] initWithPattern:@"^(T[a-z0-9]{3})?(B[a-z]{3})?(D[a-z]{2})?(A[0-9])(S[0-9])?(L[a-z]{2})?X([a-z]*)((?:_[A-Za-z0-9]+)*)$"
							    options:0 error:NULL];
		told = [[NSMutableDictionary alloc] init];
	});
	NSString *(^part)(NSTextCheckingResult *, NSUInteger, NSString *) = ^NSString *(NSTextCheckingResult *m, NSUInteger i, NSString *of) {
		NSRange r = [m rangeAtIndex:i];

		return r.location == NSNotFound ? @"" : [of substringWithRange:r];
	};
	NSString *want = [frag substringFromIndex:[prefix length]];
	NSTextCheckingResult *w = [form firstMatchInString:want options:0 range:NSMakeRange(0, [want length])];

	if (w == nil) {
		return nil;
	}
	for (NSString *candidate in hm_ca_frag_vert) {
		if (![candidate hasPrefix:prefix] || hm_ca_variants[candidate] == nil) {
			continue;
		}
		NSString *have = [candidate substringFromIndex:[prefix length]];
		NSTextCheckingResult *h = [form firstMatchInString:have options:0 range:NSMakeRange(0, [have length])];
		BOOL same = h != nil;
		NSInteger cost = 0;

		for (NSUInteger i = 1; same && i <= 6; i++) {
			same = [part(w, i, want) isEqualToString:part(h, i, have)];
		}
		if (!same) {
			continue;
		}
		NSString *wantFlags = part(w, 7, want), *haveFlags = part(h, 7, have);
		NSArray *wantIn = [part(w, 8, want) componentsSeparatedByString:@"_"], *haveIn = [part(h, 8, have) componentsSeparatedByString:@"_"];

		if ([wantIn count] != [haveIn count]) {
			continue;
		}
		for (NSUInteger i = 0; i < [wantIn count]; i++) {
			/* (an input that does more than was asked for last: IsrcN3Oc3mtc4 is a colour matrix, not a plain sample) */
			cost += [wantIn[i] isEqualToString:haveIn[i]] ? 0 : 100 + labs((long)[haveIn[i] length] - (long)[wantIn[i] length]);
		}
		for (NSUInteger i = 0; i < [wantFlags length]; i++) {
			cost += [haveFlags rangeOfString:[wantFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 3 : 0;
		}
		for (NSUInteger i = 0; i < [haveFlags length]; i++) {
			cost += [wantFlags rangeOfString:[haveFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 10 : 0;
		}
		if (cost < bestCost || (cost == bestCost && [candidate compare:best] == NSOrderedAscending)) {
			best = candidate;
			bestCost = cost;
		}
	}
	@synchronized (told) {
		if (told[frag] == nil) {
			told[frag] = @YES;
			hm_print("CoreAnimation's %s is not in the library: %s stands in for it\n", [want UTF8String],
				 best != nil ? [[best substringFromIndex:[prefix length]] UTF8String] : "nothing of the same kind");
		}
	}
	return best;
}

/* The module to compile for FUNCTION (of the pipeline labelled PIPELINE, vertex stage or not): its variant when
 * CoreAnimation's labels name one, else what the function itself has. */
static NSData *
hm_bitcode_for(id function, NSString *pipeline, BOOL vertex)
{
	static unsigned said;
	NSString *name = [function respondsToSelector:@selector(name)] ? [function name] : nil, *label = nil, *chosen = nil;
	NSData *own = ((NSData *(*)(id, SEL))objc_msgSend)(function, sel_getUid("bitcodeData")), *variant = nil;

	if (name != nil && [name hasPrefix:@"edr_scale_"]) {
		/* the stand-in at compile time too: the window server gets edr_scale by a road the library hooks do not see,
		 * and the later CoreAnimation's reads buffers iOS 16.5's never binds (see hm_stand_ins) */
		static NSData *copies[2];
		static dispatch_once_t once;
		const int lpf = [name hasSuffix:@"_lpf"];

		dispatch_once(&once, ^{
			id<MTLDevice> device = [function respondsToSelector:@selector(device)] ? [function device] : nil;

			if (device == nil) device = MTLCreateSystemDefaultDevice();   /* (the function's own answered nil) */
			NSError *e = nil;
			id lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@"/hakios/share/ca-share/QuartzCore-default.metallib"]
						     error:&e];
			hm_print("inplace_copy for edr_scale: device %s, library %s%s\n", device ? "yes" : "nil", lib ? "opened" : "not opened: ",
				 lib ? "" : [[e description] UTF8String]);
			for (int i = 0; i < 2 && lib != nil; i++) {
				id f = [lib newFunctionWithName:i ? @"inplace_copy_lpf" : @"inplace_copy_lph"];

				if (f != nil && [f respondsToSelector:sel_getUid("bitcodeData")]) {
					copies[i] = [((NSData *(*)(id, SEL))objc_msgSend)(f, sel_getUid("bitcodeData")) retain];
				}
				[f release];
			}
			[lib release];
		});
		static unsigned told;
		if (told++ < 3 || (told & (told - 1)) == 0) {
			hm_print("CoreAnimation's %s: %s (%u times)\n", [name UTF8String], copies[lpf] != nil ?
				 "compiled as inplace_copy, the source as it is" : "no inplace_copy to stand in, its own module", told);
		}
		if (copies[lpf] != nil) {
			return copies[lpf];
		}
		return own;
	}
	if (name == nil || ![name hasPrefix:@"fixed_"]) {
		return own;
	}
	hm_ca_load();
	if ([function respondsToSelector:@selector(label)]) {
		label = [function label];
	}
	if (label != nil && (variant = hm_ca_variants[label]) != nil) {
		chosen = label;
	} else if (pipeline != nil && hm_ca_pipelines[pipeline] != nil) {
		NSArray *pair = hm_ca_pipelines[pipeline];

		chosen = vertex ? pair[0] : ([pair count] > 1 ? pair[1] : nil);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	} else if (pipeline != nil && [pipeline hasPrefix:@"com.apple.coreanimation.draw."]) {
		/* a pipeline CoreAnimation makes at run time, which the library does not name: its fragment function is the
		 * spec after the first '_' (so in all 986 the library names) and its vertex one the one every pipeline of that
		 * fragment function has (one each, in all 444) -- picked apart, a pipeline got the wrong vertex variant and
		 * the link refused it ("reads varying slot 33, which the vertex stage does not write"), and CoreAnimation
		 * aborted the window server */
		NSString *spec = [pipeline substringFromIndex:[@"com.apple.coreanimation.draw." length]];
		NSRange under = [spec rangeOfString:@"_"];
		NSString *frag = under.location != NSNotFound ?
			[@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;

		if (frag != nil && hm_ca_variants[frag] == nil) {
			frag = hm_ca_nearest(frag);
		}
		chosen = frag == nil ? nil : (vertex ? hm_ca_frag_vert[frag] : frag);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	}
	if (variant == nil || said++ < 40) {
		hm_print("CoreAnimation's %s (label %s, pipeline %s): %s%s\n", [name UTF8String], label ? [label UTF8String] : "none",
			 pipeline ? [pipeline UTF8String] : "none", variant ? "the variant " : "no variant: its own module",
			 variant ? [chosen UTF8String] : "");
	}
	return variant != nil ? variant : own;
}

/* The same choice for UniXNU's Metal on Vulkan (metal_m2v=1), whose functions are its own objects: by the function's name,
 * its label and the pipeline's (native_bridge_metal_variant_hook, NativeBridgeMetalFrontend.mm: variantFunction()). */
static const void *
hm_m2v_variant(const char *name, const char *label, const char *pipeline, int vertex, size_t *length)
{
	static unsigned said;
	NSString *chosen = nil;
	NSData *variant = nil;

	if (name == NULL || strncmp(name, "fixed_", 6) != 0) {
		return NULL;
	}
	hm_ca_load();
	NSString *flabel = label ? @(label) : nil, *plabel = pipeline ? @(pipeline) : nil;
	if (flabel != nil && (variant = hm_ca_variants[flabel]) != nil) {
		chosen = flabel;
	} else if (plabel != nil && hm_ca_pipelines[plabel] != nil) {
		NSArray *pair = hm_ca_pipelines[plabel];

		chosen = vertex ? pair[0] : ([pair count] > 1 ? pair[1] : nil);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	} else if (plabel != nil && [plabel hasPrefix:@"com.apple.coreanimation.draw."]) {
		NSString *spec = [plabel substringFromIndex:[@"com.apple.coreanimation.draw." length]];
		NSRange under = [spec rangeOfString:@"_"];
		NSString *frag = under.location != NSNotFound ?
			[@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;

		if (frag != nil && hm_ca_variants[frag] == nil) {
			frag = hm_ca_nearest(frag);
		}
		chosen = frag == nil ? nil : (vertex ? hm_ca_frag_vert[frag] : frag);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	}
	if (said++ < 20) {
		hm_print("metal2vulkan: CoreAnimation's %s (label %s, pipeline %s): %s%s\n", name, label ? label : "none",
			 pipeline ? pipeline : "none", variant ? "the variant " : "no variant", variant ? [chosen UTF8String] : "");
	}
	if (variant == nil) {
		return NULL;
	}
	*length = [variant length];
	return [variant bytes];         /* (the dictionary keeps it for good) */
}

static void
hm_dump_function(const char *label, id function, const char *key, const hakios_metal_constant *constants, unsigned count)
{
	char args[1024] = {0};
	size_t size = sizeof(args) - 1;
	const char *at;

	if (function == nil || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (at = strstr(args, key)) == NULL ||
	    ![function respondsToSelector:sel_getUid("bitcodeData")]) {
		return;
	}
	at += strlen(key);
	if (*at == ':') {
		const char *name = [[function name] UTF8String];
		bool listed = false;

		for (const char *p = at + 1; name != NULL && *p != '\0' && *p != ' ' && !listed; p += strcspn(p, ", ") + (p[strcspn(p, ", ")] == ',')) {
			size_t len = strcspn(p, ", ");

			listed = strlen(name) == len && strncmp(p, name, len) == 0;
		}
		if (!listed) {
			return;
		}
	}
	NSData *air = hm_bitcode_for(function, nil, NO);
	const uint8_t *b = (const uint8_t *)[air bytes];

	for (NSUInteger o = 0; o < [air length]; o += 64) {
		char line[160];
		size_t n = 0;

		for (NSUInteger i = o; i < o + 64 && i < [air length]; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", b[i]);
		hm_print("dump refused-%s %s %06lx %s\n", label, [[function name] UTF8String], (unsigned long)o, line);
	}
	for (unsigned i = 0; i < count; i++) {
		hm_print("dump constant-%s %s %u %#llx hi %#llx\n", label, [[function name] UTF8String], constants[i].index,
			 (unsigned long long)constants[i].bits, (unsigned long long)constants[i].bits_hi);
	}
}

/* boot-arg metal_air_dump=1: BYTES (a module of LENGTH) as "airdump: FNV LENGTH OFFSET HEX" lines of 400 bytes, which
 * tools/airdump.py puts together again on the host -- for a module no metallib holds (a linked stitched function) */
static void hm_air_dump_raw(const uint8_t *bytes, size_t length);

static void
hm_air_dump_bytes(const uint8_t *bytes, size_t length)
{
	static int dump = -1;

	if (dump < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		dump = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_air_dump=1") != NULL;
	}
	if (!dump || bytes == NULL) {
		return;
	}
	hm_air_dump_raw(bytes, length);
}

/* the airdump lines themselves, whoever asked (metal_air_dump=1, metal_rbtrace=1) */
static void
hm_air_dump_raw(const uint8_t *bytes, size_t length)
{
	uint64_t fnv = 0xcbf29ce484222325ull;

	if (bytes == NULL) {
		return;
	}
	for (size_t i = 0; i < length; i++) {
		fnv = (fnv ^ bytes[i]) * 0x100000001b3ull;
	}
	for (size_t off = 0; off < length; off += 400) {
		char hex[801];
		const size_t end = MIN(length, off + 400);

		for (size_t i = off; i < end; i++) {
			snprintf(hex + 2 * (i - off), 3, "%02x", bytes[i]);
		}
		hm_print("airdump: %016llx %lu %lu %s\n", (unsigned long long)fnv, (unsigned long)length, (unsigned long)off, hex);
	}
}

static void
hm_dump_refused(const char *label, id function)
{
	hm_dump_function(label, function, "metal_dump=refused", NULL, 0);
}

#define HM_FN_MEMO_MAX 1024
@interface HMFnMemoEntry : NSObject {
@public
	id library;             /* retained: the pointer in the key stays this library's */
	id value;               /* retained: the function (nil for a declaration entry) */
	NSData *air;            /* a declaration entry: the function's AIR hash, or nil */
	NSArray *declared;      /* a declaration entry: the function's MTLFunctionConstants by index */
	BOOL replayed;          /* made by the replay thread, not by a call (for the line's "replay hits") */
	unsigned long long stamp;
}
- (BOOL)valueIsSet;
@end
@implementation HMFnMemoEntry
- (BOOL)valueIsSet
{
	return value != nil;
}
- (void)dealloc
{
	[library release];
	[value release];
	[declared release];
	[air release];
	[super dealloc];
}
@end


/*
 * The capability probe, for finding what a process decides by (MPSDevice::GetMPSDevice at profile 7). Both read once from
 * kern.bootargs, up to 255 characters of value each, and both are off when absent: no behaviour changes.
 *
 * metal_caps_log=1 (default 0): each capability query the device class answers (supportsFamily:, supportsFeatureSet:,
 * supportsTextureSampleCount:, and every selector of hm_caps.h HM_CAPS_SELECTORS: readWriteTextureSupport,
 * argumentBuffersSupport, supportsTileShaders, supportsRaytracing, supportsFunctionPointers, supportsDynamicLibraries, the
 * *FromRender ones, supportsRasterOrderGroups, areRasterOrderGroupsSupported, supportsMemorylessRenderTargets,
 * supportsLossyCompression, supportsExtendedXR10Formats, supportsCorrectTextureUsageBits, supports32BitFloatFiltering,
 * supportsBCTextureCompression, supportsPullModelInterpolation, supportsShaderBarycentricCoordinates) is written once per distinct (calling image, selector, argument, answer) as
 * "caps: IMAGE selector arg -> answer", 300 lines at most per process. The calling image is the one the return address
 * is in (dladdr).
 *
 * metal_caps_deny=IMAGE:family,family;IMAGE:family (default QuartzCore:1004): a caller whose image's basename contains
 * IMAGE is answered NO by supportsFamily: for the numeric MTLGPUFamily values listed, whatever the profile claims; for MPS,
 * say metal_caps_deny=MPSCore:1006 (GetMPSDevice's caller image is MPSCore, so MetalPerformanceShaders never matches it;
 * this deny makes MPS take the 1005 A12 default variant). The value adds to the default (CoreAnimation's compute blur
 * off: hm_caps.h HM_CAPS_DENY_DEFAULT); a value starting with '-' replaces it, and metal_caps_deny=- denies nothing.
 *
 * metal_caps_set=SELECTOR=VALUE,SELECTOR=VALUE (default unset): the answer of a selector of that list, decimal, matched by
 * its exact name, whatever the default is (hm_caps.h: Adreno's NO for tile shaders, raster order groups, memoryless
 * targets, lossy compression, extended XR10, ray tracing, function pointers and dynamic libraries; argument buffers
 * tier 1; the rest are Apple's own answer; supportsCorrectTextureUsageBits does not exist unless named), e.g.
 * metal_caps_set=supportsCorrectTextureUsageBits=1. A piece that names no such selector is skipped. The effective answers
 * are written once as "caps set:" at the first queue, and metal_caps_log=1 shows each query.
 */
static struct hm_caps_values hm_caps_value;
static struct hm_caps_deny hm_caps_deny_list;
static struct hm_caps_seen hm_caps_seen_set;
static os_unfair_lock hm_caps_lock = OS_UNFAIR_LOCK_INIT;
static int hm_caps_log_on;
static int hm_caps_any;      /* either one is on */

/* the value of NAME ("metal_caps_deny=") when it starts the boot line or follows a space, up to the next space */
static void
hm_boot_arg(const char *name, char *out, size_t size)
{
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	const char *at;

	out[0] = '\0';
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) return;
	for (at = strstr(args, name); at != NULL; at = strstr(at + 1, name)) {
		if (at == args || at[-1] == ' ') {
			size_t n = strcspn(at + strlen(name), " ");

			if (n >= size) n = size - 1;
			memcpy(out, at + strlen(name), n);
			out[n] = '\0';
			return;
		}
	}
}

static inline int
hm_caps_active(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char log[256], deny[256], spec[300], set[256], fnptr[8];

		hm_boot_arg("metal_caps_log=", log, sizeof(log));
		hm_boot_arg("metal_caps_deny=", deny, sizeof(deny));
		hm_caps_log_on = log[0] != '\0' && strtoul(log, NULL, 0) != 0;
		hm_boot_arg("metal_caps_set=", set, sizeof(set));
		hm_caps_set_parse(&hm_caps_value, set);
		/* boot-arg metal_fnptr=0: supportsFunctionPointersFromRender answered NO, as metal_caps_set=supportsFunctionPointersFromRender=0
		 * does, in 14 characters instead of 51 (the boot line holds 607; run 213100's was 587): CoreAnimation's uber pipelines
		 * are the pa4 kind again, not the function-table fa16*pba3 (an A/B of the lock clock missing over the hero poster).
		 * metal_caps_set= naming the selector wins. */
		hm_boot_arg("metal_fnptr=", fnptr, sizeof(fnptr));
		if (strcmp(fnptr, "0") == 0 && !hm_caps_value.set[hm_caps_sel_supportsFunctionPointersFromRender]) {
			hm_caps_value.value[hm_caps_sel_supportsFunctionPointersFromRender] = 0;
		}
		hm_caps_deny_spec(deny, spec, sizeof(spec));
		hm_caps_deny_parse(&hm_caps_deny_list, spec);
		hm_caps_any = hm_caps_log_on || hm_caps_deny_list.images != 0;
	});
	return hm_caps_any;
}

/* the basename of the image RET is in */
static void
hm_caps_image(const void *ret, char *out, size_t size)
{
	Dl_info info;
	const char *image;

	if (dladdr(ret, &info) == 0 || info.dli_fname == NULL) {
		snprintf(out, size, "(unknown)");
		return;
	}
	image = strrchr(info.dli_fname, '/');
	snprintf(out, size, "%s", image != NULL ? image + 1 : info.dli_fname);
}

/* one query's line, once; ARG NULL for a selector without one */
static void
hm_caps_note(const char *image, const char *selector, const char *arg, long answer)
{
	char line[200];

	if (!hm_caps_log_on) return;
	snprintf(line, sizeof(line), "caps: %s %s %s -> %ld", image, selector, arg != NULL ? arg : "-", answer);
	os_unfair_lock_lock(&hm_caps_lock);
	int fresh = hm_caps_seen_add(&hm_caps_seen_set, line);
	os_unfair_lock_unlock(&hm_caps_lock);
	if (fresh) hm_print("%s\n", line);
}

/* NOTE: _MTLDevice already answered the feature-query NOs (memoryless, dynamic libraries, function pointers, ray tracing,
 * *FromRender) through a nil _featureQueries, and argument buffers are tier 1 already (src/metal_caps.m): they are no-ops
 * for external callers' behaviour; only tile shaders, ROG, lossy compression and extended XR10 change it. Apple-internal
 * readers of _featureQueries do not see these. Do not credit a phone A/B to the others. */
/* what a query is answered, after the deny list (families only) and with its line logged; RET is the caller's address */
static long
hm_caps_answer(const void *ret, const char *selector, long argument, int has_argument, int family, long answer)
{
	char image[64], arg[24] = "";

	hm_caps_image(ret, image, sizeof(image));
	if (family && answer != 0 && hm_caps_denied(&hm_caps_deny_list, image, (unsigned long)argument)) answer = 0;
	if (has_argument) snprintf(arg, sizeof(arg), "%ld", argument);
	hm_caps_note(image, selector, has_argument ? arg : NULL, answer);
	return answer;
}

/* a selector without an argument, answered as hm_caps.h HM_CAPS_SELECTORS says (metal_caps_set= first, then the default;
 * HM_CAPS_BASE asks Apple's class). No image lookup unless logging. */
#define HM_CAPS_PLAIN(type, name)								\
- (type)name											\
{												\
	(void)hm_caps_active();									\
	long answer = hm_caps_value.value[hm_caps_sel_##name];					\
												\
	if (answer == HM_CAPS_BASE) answer = (long)[super name];				\
	if (hm_caps_log_on) answer = hm_caps_answer(__builtin_return_address(0), #name, 0, 0, 0, answer);	\
	return (type)answer;									\
}

@implementation HakiosMetalDevice

/* Declared at +load because Metal loads this bundle and is therefore already in the process; -initWithAcceleratorPort:
 * declares it again for a process that loaded the bundle by hand before asking Metal anything. */
static void
hm_ensure_spi(Class cls)
{
	hm_adopt(cls, objc_getProtocol("MTLDeviceSPI"), "MTLDeviceSPI");
}

+ (void)load
{
	hm_ensure_spi(self);
	/* no class in the cache implements it, and CoreAnimation tests respondsToSelector: first: add it only when asked */
	(void)hm_caps_active();
	if (hm_caps_value.set[hm_caps_sel_supportsCorrectTextureUsageBits]) {
		const BOOL usage = hm_caps_value.value[hm_caps_sel_supportsCorrectTextureUsageBits] != 0;

		class_addMethod(self, @selector(supportsCorrectTextureUsageBits),
				imp_implementationWithBlock(^BOOL(id me) { (void)me; return usage; }), "c@:");
	}
}

HM_REFUSES_OUT_LOUD

/* An argument encoder for buffer INDEX of FUNCTION, from what the function's AIR says the set holds; nil, said, when it has
 * no set there or the front end refused it. */
static id
hm_function_argument_encoder(id function, NSUInteger index)
{
	NSData *air = hm_bitcode_for(function, nil, NO);
	NSString *name = [(id<MTLFunction>)function name];
	unsigned *ids, *offsets;
	int n;

	n = air != nil ? hakios_metal_argument_buffer_layout([air bytes], [air length], (unsigned)index, NULL, NULL, 0) : -1;
	if (n <= 0) {
		hm_print("refused: an argument encoder for buffer %lu of %s: %s; it returns nil\n", (unsigned long)index,
			 name != nil ? [name UTF8String] : "a function", air != nil ? hakios_metal_error() : "no bitcodeData");
		return nil;
	}
	ids = calloc((size_t)n, sizeof(unsigned));
	offsets = calloc((size_t)n, sizeof(unsigned));
	{
		const int filled = hakios_metal_argument_buffer_layout([air bytes], [air length], (unsigned)index, ids, offsets, (unsigned)n);

		if (filled != n) {
			hm_print("refused: an argument encoder for buffer %lu of %s: its layout read %d members, then %d: %s; it returns nil\n",
				 (unsigned long)index, name != nil ? [name UTF8String] : "a function", n, filled, filled < 0 ? hakios_metal_error() : "");
			free(ids);
			free(offsets);
			return nil;
		}
	}
	id encoder = [[HakiosMetalArgumentEncoder alloc] initWithDevice:[(id<MTLFunction>)function device] ids:ids offsets:offsets
								     count:(NSUInteger)n];
	char source[96];

	snprintf(source, sizeof(source), "buffer %lu of %s", (unsigned long)index, name != nil ? [name UTF8String] : "a function");
	[encoder hakiosSetSource:source];
	free(ids);
	free(offsets);
	return encoder;
}

/*
 * MTLFunction's -newArgumentEncoderWithBufferIndex: (and its reflection: form), for functions of this device. Metal's
 * own builds the encoder from the reflection Apple's GPU compiler writes beside a function; no function here has any,
 * so for every index it asserts "bufferIndex 0 does not identify an argument buffer" and aborts the process -- which
 * is how Resident Evil 4 ended, before its first frame. The class's two methods are wrapped once: a function whose
 * device is this one gets an encoder laid out by the metadata, any other the original's answer.
 */
static void
hm_functions_encode_from_metadata(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class c = objc_getClass("_MTLFunction");
		SEL plain = sel_getUid("newArgumentEncoderWithBufferIndex:");
		SEL reflected = sel_getUid("newArgumentEncoderWithBufferIndex:reflection:");
		Method m;

		if (c == Nil) {
			hm_print("no _MTLFunction class: argument encoders from functions stay Metal's own\n");
			return;
		}
		if ((m = class_getInstanceMethod(c, plain)) != NULL) {
			id (*original)(id, SEL, NSUInteger) = (id (*)(id, SEL, NSUInteger))method_getImplementation(m);
			method_setImplementation(m, imp_implementationWithBlock(^id(id self, NSUInteger index) {
				if (![[(id<MTLFunction>)self device] isKindOfClass:[HakiosMetalDevice class]]) return original(self, plain, index);
				return hm_function_argument_encoder(self, index);
			}));
		}
		if ((m = class_getInstanceMethod(c, reflected)) != NULL) {
			id (*original)(id, SEL, NSUInteger, id *) = (id (*)(id, SEL, NSUInteger, id *))method_getImplementation(m);
			method_setImplementation(m, imp_implementationWithBlock(^id(id self, NSUInteger index, id *reflection) {
				if (![[(id<MTLFunction>)self device] isKindOfClass:[HakiosMetalDevice class]]) {
					return original(self, reflected, index, reflection);
				}
				if (reflection != NULL) *reflection = nil;   /* no reflection here: the encoder is the whole answer */
				return hm_function_argument_encoder(self, index);
			}));
		}
	});
}

/*
 * Functions CoreAnimation of iOS 16.5 asks its library for that the library given it (QuartzCore-default.metallib:
 * this image's uber shaders and a later CoreAnimation's other functions) does not have under that name, each answered
 * with the nearest one it has: luma_boost (a picture's luminance raised) by inplace_copy, the picture as it is -- both
 * read only the source at texture 3 beside std_vert1 (Metal's reflection on a Mac); edr_scale, tried first, reads
 * buffers 5 and 7 that CoreAnimation binds for neither, and its draws were refused. A function asked for that the
 * library has is never touched. (hakios)
 */
static const char *const hm_stand_ins[][3] = {
	/* asked for, given instead, "always" when the library's own is the wrong one (not just missing) */
	{ "luma_boost_lph", "inplace_copy_lph", "" },
	{ "luma_boost_lpf", "inplace_copy_lpf", "" },
	/* the later CoreAnimation's edr_scale reads buffers 5 and 7 and texture 9; iOS 16.5's binds three fragment
	 * buffers and its source at 3, and 3 259 of its draws were refused in one run (logs/163451-run.log) */
	{ "edr_scale_lph", "inplace_copy_lph", "always" },
	{ "edr_scale_lpf", "inplace_copy_lpf", "always" },
};
static id (*hm_orig_fn_name)(id, SEL, NSString *);
static id (*hm_orig_fn_constants)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **);

static NSString *
hm_stand_in(NSString *name, BOOL found)
{
	for (size_t i = 0; name != nil && i < sizeof(hm_stand_ins) / sizeof(hm_stand_ins[0]); i++) {
		if (strcmp([name UTF8String], hm_stand_ins[i][0]) == 0 && (!found || hm_stand_ins[i][2][0] != 0)) {
			return [NSString stringWithUTF8String:hm_stand_ins[i][1]];
		}
	}
	return nil;
}

static id
hm_fn_name(id self, SEL sel, NSString *name)
{
	id f = hm_orig_fn_name(self, sel, name);
	NSString *other = hm_stand_in(name, f != nil);

	if (other != nil) {
		[f release];
		f = hm_orig_fn_name(self, sel, other);
	}
	if (other != nil && f != nil) {
		HM_ONCE("the library has no %s: %s stands in for it\n", [name UTF8String], [other UTF8String]);
	}
	return f;
}

static id hm_fn_constants(id self, SEL sel, NSString *name, MTLFunctionConstantValues *values, NSError **error);
static void hm_fn_async_install(Class library);

/* the base class's call with the stand-ins (below: hm_fn_constants times it and memoises it) */
static id
hm_fn_constants_stock(id self, SEL sel, NSString *name, MTLFunctionConstantValues *values, NSError **error)
{
	id f = hm_orig_fn_constants(self, sel, name, values, error);
	NSString *other = hm_stand_in(name, f != nil);

	if (other != nil) {
		[f release];
		f = hm_orig_fn_constants(self, sel, other, values, error);
	}
	if (other != nil && f != nil) {
		if (error != NULL) *error = nil;
		HM_ONCE("the library has no %s: %s stands in for it (with constants)\n", [name UTF8String], [other UTF8String]);
	}
	return f;
}

static void
hm_library_stand_ins(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class library = NSClassFromString(@"_MTLLibrary");
		Method a = library ? class_getInstanceMethod(library, @selector(newFunctionWithName:)) : NULL;
		Method b = library ? class_getInstanceMethod(library, @selector(newFunctionWithName:constantValues:error:)) : NULL;

		if (a != NULL) hm_orig_fn_name = (id (*)(id, SEL, NSString *))method_setImplementation(a, (IMP)hm_fn_name);
		if (b != NULL) hm_orig_fn_constants = (id (*)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **))
			method_setImplementation(b, (IMP)hm_fn_constants);
		if (library != Nil) hm_fn_async_install(library);
	});
}

/*
 * (hakios) boot-arg ca_prof=US, the window server: every US microseconds every thread of the process is looked at
 * -- running or waiting -- and its stack taken (the program counter, the link register, the frame chain); every
 * CA_PROF_DUMP looks the most frequent stacks of each named thread go to the log as "ca-prof: THREAD N%: ...", with
 * the image and offset of each address. Where CoreAnimation's render loop waits on the Metal road is what this is for.
 */
#define CA_PROF_SLOTS   4096
#define CA_PROF_DUMP    400
#define CA_PROF_DEPTH   10
static unsigned ca_prof_us;
static struct {
	char name[32];
	uint64_t stack[CA_PROF_DEPTH];
	unsigned count;
} ca_prof_table[CA_PROF_SLOTS];

static int
ca_prof_order(const void *a, const void *b)
{
	const typeof(ca_prof_table[0]) *x = a, *y = b;
	int byname = strcmp(x->name, y->name);

	return byname != 0 ? byname : (int)y->count - (int)x->count;
}

static void *
ca_prof_main(__unused void *argument)
{
	unsigned looks = 0;
	thread_t self = mach_thread_self();

	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t n = 0;

		usleep(ca_prof_us);
		if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) {
			continue;
		}
		looks++;
		for (mach_msg_type_number_t t = 0; t < n; t++) {
			thread_extended_info_data_t ext;
			mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
			arm_thread_state64_t state;
			mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
			uint64_t stack[CA_PROF_DEPTH] = { 0 }, hash = 0;

			if (threads[t] == self || thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &count) != KERN_SUCCESS ||
			    thread_suspend(threads[t]) != KERN_SUCCESS) {
				mach_port_deallocate(mach_task_self(), threads[t]);
				continue;
			}
			kern_return_t got = thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&state, &state_count);
			if (got == KERN_SUCCESS) {
				uint64_t sp = arm_thread_state64_get_sp(state), fp = arm_thread_state64_get_fp(state), top = 0;
				pthread_t pt = pthread_from_mach_thread_np(threads[t]);

				/* the frame chain is followed only within the thread's own stack (another thread's frame pointer
				 * read blindly faulted the window server: SIGSEGV, logs/155201-run.log) */
				if (pt != NULL) top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pt);
				stack[0] = arm_thread_state64_get_pc(state);
				stack[1] = arm_thread_state64_get_lr(state);
				for (unsigned d = 2; d < CA_PROF_DEPTH && top != 0 && fp >= sp && fp + 16 <= top && (fp & 15) == 0; d++) {
					const uint64_t *record = (const uint64_t *)(uintptr_t)fp;

					stack[d] = record[1];
					if (record[0] <= fp) break;
					fp = record[0];
				}
			}
			thread_resume(threads[t]);
			mach_port_deallocate(mach_task_self(), threads[t]);
			if (got != KERN_SUCCESS) continue;
			for (unsigned d = 0; d < CA_PROF_DEPTH; d++) hash = (hash ^ stack[d]) * 0x9e3779b97f4a7c15ull;
			for (size_t c = 0; ext.pth_name[c] != 0; c++) hash = (hash ^ (uint8_t)ext.pth_name[c]) * 0x100000001b3ull;
			for (unsigned i = (unsigned)(hash >> 32) % CA_PROF_SLOTS, probes = 0; probes < CA_PROF_SLOTS; i = (i + 1) % CA_PROF_SLOTS, probes++) {
				if (ca_prof_table[i].count == 0 || (memcmp(ca_prof_table[i].stack, stack, sizeof(stack)) == 0 &&
				    strncmp(ca_prof_table[i].name, ext.pth_name, sizeof(ca_prof_table[i].name)) == 0)) {
					memcpy(ca_prof_table[i].stack, stack, sizeof(stack));
					strlcpy(ca_prof_table[i].name, ext.pth_name[0] ? ext.pth_name : "(unnamed)", sizeof(ca_prof_table[i].name));
					ca_prof_table[i].count++;
					break;
				}
			}
		}
		vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_t));
		if (looks < CA_PROF_DUMP) continue;
		qsort(ca_prof_table, CA_PROF_SLOTS, sizeof(ca_prof_table[0]), ca_prof_order);
		hm_print("ca-prof: %u looks at every thread\n", looks);
		for (unsigned i = 0, shown = 0; i < CA_PROF_SLOTS; i++) {
			char line[1400];
			int at;

			if (ca_prof_table[i].count == 0 || (i > 0 && strcmp(ca_prof_table[i].name, ca_prof_table[i - 1].name) == 0 && ++shown > 4)) continue;
			if (i == 0 || strcmp(ca_prof_table[i].name, ca_prof_table[i - 1].name) != 0) shown = 0;
			if (strstr(ca_prof_table[i].name, "render") == NULL && strstr(ca_prof_table[i].name, "coreanimation") == NULL &&
			    strstr(ca_prof_table[i].name, "hakios") == NULL && strcmp(ca_prof_table[i].name, "(unnamed)") != 0) continue;
			at = snprintf(line, sizeof(line), "ca-prof: %s %.0f%%:", ca_prof_table[i].name, 100.0 * ca_prof_table[i].count / looks);
			for (unsigned d = 0; d < CA_PROF_DEPTH && ca_prof_table[i].stack[d] != 0 && at < (int)sizeof(line) - 80; d++) {
				Dl_info where = { 0 };
				const char *image = "?", *slash;
				uint64_t offset = ca_prof_table[i].stack[d];

				if (dladdr((void *)(uintptr_t)offset, &where) != 0 && where.dli_fname != NULL) {
					image = (slash = strrchr(where.dli_fname, '/')) != NULL ? slash + 1 : where.dli_fname;
					offset -= (uint64_t)(uintptr_t)where.dli_fbase;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s+0x%llx(%s)", image, (unsigned long long)offset,
					       where.dli_sname != NULL ? where.dli_sname : "?");
			}
			hm_print("%s\n", line);
		}
		memset(ca_prof_table, 0, sizeof(ca_prof_table));
		looks = 0;
	}
	return NULL;
}

static void
ca_prof_start(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;
		pthread_t sampler;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (at = strstr(args, "ca_prof=")) == NULL) return;
		ca_prof_us = (unsigned)atoi(at + 8);
		if (ca_prof_us == 0) return;
		pthread_create(&sampler, NULL, ca_prof_main, NULL);
		hm_print("ca-prof: every thread looked at every %u us\n", ca_prof_us);
	});
}

/* UniXNU's Metal on Vulkan (NativeBridgeMetalFrontend.h), there when the bundle is linked with it (M2V=1) */
extern id native_bridge_metal_open(const char *loader, const char *cache, uint64_t registryID,
				   void (*missing)(const char *, const char *)) __attribute__((weak_import));
extern uint64_t native_bridge_metal_first_problem(char *out, size_t size) __attribute__((weak_import));
extern size_t native_bridge_metal_status(char *out, size_t size) __attribute__((weak_import));
extern size_t native_bridge_metal_formats(char *out, size_t size) __attribute__((weak_import));
extern const void *(*native_bridge_metal_variant_hook)(const char *, const char *, const char *, int, size_t *) __attribute__((weak_import));
static const void *hm_m2v_variant(const char *name, const char *label, const char *pipeline, int vertex, size_t *length);

static char hm_m2v_last_stderr[400];   /* the last line of Turnip's or the runtime's that said error, refused or warning */

static void
hm_m2v_missing(const char *class, const char *selector)
{
	hm_print("metal2vulkan: no -[%s %s]\n", class, selector);
}

/*
 * The processes shown the device besides the window server: those whose Metal was seen to work (a comma-separated
 * list; none yet). iconservicesagent was tried: it draws icons with RenderBox (SwiftUI's renderer) and IconRendering's
 * effects, and with the device its home screen icons came out with parts of their symbols missing -- RenderBox's
 * custom effects call visible functions this plug-in does not link (custom_fn, custom_blend) -- where without one it
 * draws them whole on the processor. metal_procs=iconservicesagent shows it the device again, to work on that.
 */
#define HM_SHOWN        ""

/* whether this process is the window server, the client the CoreAnimation-only parts of this plug-in were made for */
static bool
hm_window_server(void)
{
	static int is = -1;

	if (is < 0) {
		const char *name = getprogname();

		is = name != NULL && strcmp(name, "backboardd") == 0;
	}
	return is != 0;
}

/* whether the process NAME is shown the device: the window server, HM_SHOWN, boot-arg metal_procs=NAME,NAME, or
 * every process with metal_all=1 */
static bool
hm_shown(const char *name)
{
	char args[1024] = "", list[512];
	size_t size = sizeof(args) - 1;
	const char *at;

	if (name == NULL) {
		return false;
	}
	if (strcmp(name, "backboardd") == 0) {
		return true;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		args[0] = 0;
	}
	if (strstr(args, "metal_all=1") != NULL) {
		return true;
	}
	snprintf(list, sizeof(list), "%s", HM_SHOWN);
	/* (every metal_procs= among the boot-args: the board's own list and a run's) */
	for (at = args; (at = strstr(at, "metal_procs=")) != NULL; at += 12) {
		size_t used = strlen(list);

		snprintf(list + used, sizeof(list) - used, ",%.*s", (int)strcspn(at + 12, " "), at + 12);
	}
	for (char *word = list, *next; word != NULL; word = next) {
		if ((next = strchr(word, ',')) != NULL) {
			*next++ = 0;
		}
		if (*word != 0 && strcmp(word, name) == 0) {
			return true;
		}
	}
	return false;
}

static unsigned hm_boot_arg_uint(const char *name);

static bool
hm_boot_arg_set(const char *what)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, what) != NULL;
}

/*
 * boot-arg metal_unstick=1 (default 0: nothing is installed): CAMetalLayer drawable stall recovery. An app with a 3-drawable pool can
 * block inside -nextDrawable when CoreAnimation holds superseded images until the layer is flushed, and then ends on a watchdog abort
 * (0x8badf00d) or black frames. -nextDrawable is wrapped to note the layer and when the call began; a 250 ms timer finds a call that has
 * waited 400 ms or more and toggles the layer's textureUsage (public selectors: the PixelFormatView bit flipped and put back), which makes
 * the layer flush its queue. At most one unstick a second. Design from oosexgang's HakiOS, commit 2d101f8c (hmd_unstick, ArcturusEngineCA.m);
 * hand-ported: only -nextDrawable is wrapped here (the present counters there are statistics only). Installed from the device's init of a
 * client process, never the window server. Log: "HakiosMetal: drawables: unstick #N after M ms" (the first 8, then every 32nd).
 */
static _Atomic uint64_t hmu_since;     /* mach_absolute_time of the oldest -nextDrawable still waiting, 0: none */
static _Atomic int hmu_main;
static _Atomic uint64_t hmu_calls, hmu_unstuck;
static os_unfair_lock hmu_lock = OS_UNFAIR_LOCK_INIT;
static void *hmu_layer;                /* (retained) the last layer asked */
static IMP hmu_orig_next;

static uint64_t
hmu_ms(uint64_t ticks)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return ticks * tb.numer / tb.denom / 1000000;
}

static id
hmu_next(id self, SEL cmd)
{
	uint64_t began = mach_absolute_time(), none = 0;
	bool mine = atomic_compare_exchange_strong(&hmu_since, &none, began);
	id drawable;

	if (mine) {
		atomic_store(&hmu_main, pthread_main_np());
	}
	os_unfair_lock_lock(&hmu_lock);
	if (hmu_layer != (void *)self) {
		void *old = hmu_layer;

		hmu_layer = (void *)CFRetain((CFTypeRef)self);
		if (old != NULL) {
			CFRelease((CFTypeRef)old);
		}
	}
	os_unfair_lock_unlock(&hmu_lock);
	drawable = ((id (*)(id, SEL))hmu_orig_next)(self, cmd);
	if (mine) {
		atomic_store(&hmu_since, 0);
	}
	atomic_fetch_add(&hmu_calls, 1);
	return drawable;
}

static void
hmu_tick(void)
{
	static uint64_t last;
	uint64_t since = atomic_load(&hmu_since), now = mach_absolute_time(), blocked = 0, n;
	void *layer;
	SEL get = @selector(textureUsage), set = @selector(setTextureUsage:);

	if (since == 0 || now <= since) {
		return;
	}
	blocked = hmu_ms(now - since);
	if (blocked < 400 || (last != 0 && hmu_ms(now - last) < 1000)) {
		return;
	}
	os_unfair_lock_lock(&hmu_lock);
	layer = hmu_layer != NULL ? (void *)CFRetain((CFTypeRef)hmu_layer) : NULL;
	os_unfair_lock_unlock(&hmu_lock);
	if (layer == NULL) {
		return;
	}
	last = now;
	{
		id l = (id)layer;

		if ([l respondsToSelector:get] && [l respondsToSelector:set]) {
			NSUInteger usage = ((NSUInteger (*)(id, SEL))objc_msgSend)(l, get);

			((void (*)(id, SEL, NSUInteger))objc_msgSend)(l, set, usage ^ MTLTextureUsagePixelFormatView);
			((void (*)(id, SEL, NSUInteger))objc_msgSend)(l, set, usage);
			n = atomic_fetch_add(&hmu_unstuck, 1) + 1;
			if (n <= 8 || n % 32 == 0) {
				hm_print("drawables: unstick #%llu after %llu ms%s\n", (unsigned long long)n, (unsigned long long)blocked,
				    atomic_load(&hmu_main) ? " (main thread)" : "");
			}
		}
	}
	CFRelease((CFTypeRef)layer);
}

/* from -initWithAcceleratorPort after hm_shown: nothing at all unless metal_unstick=1, and never in the window server */
static void
hmu_install(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class layer;
		Method m;

		if (!hm_boot_arg_set("metal_unstick=1") || hm_window_server() || (layer = objc_getClass("CAMetalLayer")) == Nil) {
			return;
		}
		if ((m = class_getInstanceMethod(layer, @selector(nextDrawable))) == NULL) {
			return;
		}
		hmu_orig_next = method_setImplementation(m, (IMP)hmu_next);
		dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));

		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), 250 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(timer, ^{ hmu_tick(); });
		dispatch_resume(timer);
		hm_print("drawables: unstick installed (-nextDrawable wrapped, 400 ms, 1/s)\n");
	});
}

/* boot-arg metal_wsqos (default 1; metal_wsqos=0: not): the window server's threads that make command buffers are raised once to
 * QOS_CLASS_USER_INTERACTIVE (they ran below the compositor's own threads, so a frame's encoding waited behind lesser work) */
static bool
hm_ws_qos_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("metal_wsqos=0") ? 0 : 1;
	return on != 0;
}

/*
 * boot-arg metal_skip_empty (default 1; metal_skip_empty=0: every draw goes to the core as before). A draw that cannot change a pixel
 * is not handed to hakios-metal at all: no vertices or no instances, a scissor rectangle with no width or height, a scissor wholly
 * outside the colour attachment, or a viewport with no width or height. Each such draw costs what any draw costs on the render thread
 * (logs/145024-run.log, Control Center: pre, plan, emit, dedupe and the rest, 26 us in the core and 2 us of ours) and puts a state
 * change into the GPU's stream for nothing. CoreAnimation can issue them: a layer whose clip (its scissor) has been shrunk to
 * nothing by an ancestor's mask is drawn all the same. How many there are is not known yet: the count is on the fps lines.
 * Left alone, so that a wrong pixel is not possible: a pass that counts visibility (the draw's zero would be lost), an indirect draw
 * (its arguments are consumed by the draw), and the path renderer's draws (they update the coverage map first; they are judged
 * after it). A Clear the skipped draw would have spent stays owed: the next draw of the pass spends it, or -endEncoding does
 * (hm_owes_clear), so the pass ends up as it would have been had CoreAnimation never made the call.
 */
static bool
hm_skip_empty_on(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_skip_empty=0") ? 0 : 1;
		hm_print("metal_skip_empty=%d (draws that cannot change a pixel are not encoded)\n", on);
	}
	return on != 0;
}
static unsigned hm_empty_left_out;   /* draws left out by metal_skip_empty in this fps window (atomic adds) */

/* boot-arg metal_pipe_warm (default 1 since 2026-12-09; metal_pipe_warm=0: as before). A compute pipeline is compiled from its AIR at every request (no stage cache
 * behind it: iconservicesagent asked for the same three CoreImage kernels again and again, 5 to 150 ms each inside frames, the
 * "COMPILE" hitches); with this on the core keeps each compiled kernel by a hash of its bitcode and constants, makes a request
 * wait for a build in flight instead of building twice, records every kernel built in pipewarm2-PROCESS.bin of the cache directory
 * and rebuilds those on a background thread at the next start (hakios_metal_pipe_warm_start). The line of the counts, at most
 * once in 5 s, when they changed. */
static int hm_pipe_warm_on;

static void
hm_pipe_warm_report(void)
{
	static struct timespec last;
	static unsigned long long lastPre, lastAvoided, lastInFrame;
	struct timespec now;
	unsigned long long pre, ms, avoided, waited, inFrame;

	if (!hm_pipe_warm_on) return;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (last.tv_sec != 0 && (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000 < 5000) return;
	hakios_metal_pipe_warm_stats(&pre, &ms, &avoided, &waited, &inFrame);
	if (last.tv_sec != 0 && pre == lastPre && avoided == lastAvoided && inFrame == lastInFrame) return;
	last = now;
	lastPre = pre;
	lastAvoided = avoided;
	lastInFrame = inFrame;
	hm_print("pipe warm: %llu pipelines prebuilt in %llu ms; %llu in-frame builds avoided (%llu waited for a build in flight, %llu built in frames)\n",
		 pre, ms, avoided, waited, inFrame);
}

/*
 * The stitched libraries' disk cache (plugin/stitch_cache.c; boot-arg metal_stitch_cache=0 turns it off, on by default).
 * -newLibraryWithStitchedDescriptor: sent MTLCompilerService the same three CoreImage graphs of iconservicesagent at every
 * boot and again inside a run (5 to 8 s of big-core CPU per 3-minute run, in competition with the window server). A request
 * now looks for its descriptor's key on disk first: a hit is the cached .metallib rebuilt by the base class's
 * -newLibraryWithData:, a miss is the base class's call as before, whose library's metallib bytes are kept -- but only when
 * Metal rebuilds from them a library whose every function has the very bitcode of the original (hm_stitch_store), so that a
 * hit is what the compiler service would have said. A descriptor the key cannot describe in full (a node or attribute of a
 * kind not known here, a specialised function, binary archives) is not cached at all.
 *
 * The key: the cache's version, the OS build (kern.osversion), the options, the input functions in order (name, type and a
 * 128-bit hash of the bitcode: the library's identity is its AIR), and each graph (name, nodes, output node, attributes) as
 * a tree. The file is DIR/stitched/HEX.stitch of the process's own cache directory (HAKIOS_METAL_CACHE: per user).
 */
static unsigned long long hm_stitch_requests, hm_stitch_hits, hm_stitch_misses, hm_stitch_uncached, hm_stitch_baseUs, hm_stitch_saved, hm_stitch_saveFailed;

/* why a request was not cacheable (hm_stitch_key_of): the reasons' counts, and the first few said with the classes involved */
enum { HM_SW_DESC, HM_SW_ARCHIVES, HM_SW_FNAME, HM_SW_NOAIR, HM_SW_NODE, HM_SW_ATTR, HM_SW_GNAME, HM_SW_KEY, HM_SW_N };
static const char *const hm_stitch_why_names[HM_SW_N] = { "descriptor", "archives", "fname", "noair", "node", "attr", "gname", "key" };
static unsigned long long hm_stitch_why_count[HM_SW_N];
static char hm_stitch_why_detail[160];   /* the last refusal's detail, set by hm_stitch_no */

static BOOL
hm_stitch_no(int why, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static BOOL
hm_stitch_no(int why, const char *fmt, ...)
{
	va_list ap;

	__atomic_fetch_add(&hm_stitch_why_count[why], 1, __ATOMIC_RELAXED);
	va_start(ap, fmt);
	vsnprintf(hm_stitch_why_detail, sizeof(hm_stitch_why_detail), fmt, ap);
	va_end(ap);
	{
		static unsigned told;

		if (told++ < 3) hm_print("stitch cache: uncacheable (%s): %s\n", hm_stitch_why_names[why], hm_stitch_why_detail);
	}
	return NO;
}

static int
hm_stitch_cache_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("metal_stitch_cache=0") ? 0 : 1;
	return on;
}

/* the process's stitched directory, made once; NULL when there is no cache directory or it is not this user's */
static const char *
hm_stitch_dir(void)
{
	static char dir[512];
	static dispatch_once_t once;
	static BOOL ok;

	dispatch_once(&once, ^{
		ok = stitch_cache_dir(getenv("HAKIOS_METAL_CACHE"), dir, sizeof(dir)) == 0;
	});
	return ok ? dir : NULL;
}

static const char *
hm_stitch_os_build(void)
{
	static char build[64];
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		size_t size = sizeof(build) - 1;

		if (sysctlbyname("kern.osversion", build, &size, NULL, 0) != 0) strcpy(build, "unknown");
	});
	return build;
}

static unsigned long long
hm_stitch_now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)t.tv_nsec / 1000;
}

/* the counters' line, at most once in 5 s and only when they changed (hm_pipe_warm_report's style) */
static void
hm_stitch_report(void)
{
	static unsigned long long lastAt, lastRequests;
	unsigned long long now = hm_stitch_now_us(), requests = __atomic_load_n(&hm_stitch_requests, __ATOMIC_RELAXED);

	char why[160] = "";
	size_t used = 0;

	if (requests == 0 || requests == lastRequests || (lastAt != 0 && now - lastAt < 5000000ull)) return;
	lastAt = now;
	lastRequests = requests;
	for (int i = 0; i < HM_SW_N; i++) {
		unsigned long long c = __atomic_load_n(&hm_stitch_why_count[i], __ATOMIC_RELAXED);

		if (c != 0) used += (size_t)snprintf(why + used, sizeof(why) - used, "%s%s %llu", used ? ", " : "", hm_stitch_why_names[i], c);
	}
	if (used == 0) strcpy(why, "none");
	hm_print("stitch cache: %llu stitched requests, %llu hits, %llu misses, %llu uncacheable, %llu ms in the base call (%llu saved, %llu not)%s [uncacheable: %s]\n",
		 requests, __atomic_load_n(&hm_stitch_hits, __ATOMIC_RELAXED), __atomic_load_n(&hm_stitch_misses, __ATOMIC_RELAXED),
		 __atomic_load_n(&hm_stitch_uncached, __ATOMIC_RELAXED), __atomic_load_n(&hm_stitch_baseUs, __ATOMIC_RELAXED) / 1000,
		 __atomic_load_n(&hm_stitch_saved, __ATOMIC_RELAXED), __atomic_load_n(&hm_stitch_saveFailed, __ATOMIC_RELAXED),
		 hm_stitch_cache_on() ? "" : " [metal_stitch_cache=0: off]", why);
}

/* YES when OBJECT has a method SEL that returns an object (encoding '@'): Metal's undocumented methods are called
 * only then. -[_MTLLibrary libraryData] on iOS 27 returns something that is not an object, and taking it for one
 * crashed iconservicesagent with SIGBUS in libobjc (logs/150254-run.log) */
static BOOL
hm_stitch_returns(id object, SEL sel, char want)
{
	Method m = object != nil ? class_getInstanceMethod(object_getClass(object), sel) : NULL;
	char type[64] = "";

	if (m == NULL) return NO;
	method_getReturnType(m, type, sizeof(type));
	/* skip type qualifiers (r, n, N, o, O, R, V) */
	const char *t = type;
	while (*t != 0 && strchr("rnNoORV", *t) != NULL) t++;
	if (*t == want) return YES;
	static int said;
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 4)
		hm_print("stitch cache: -[%s %s] returns '%s', not '%c': not called\n", class_getName(object_getClass(object)), sel_getName(sel), type, want);
	return NO;
}

static id
hm_stitch_msg(id object, const char *name)
{
	SEL sel = sel_getUid(name);

	return hm_stitch_returns(object, sel, '@') ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

static NSUInteger
hm_stitch_msg_uint(id object, const char *name)
{
	SEL sel = sel_getUid(name);

	return [object respondsToSelector:sel] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(object, sel) : 0;
}
static NSData *hm_stitch_data_of(id object);
static unsigned hm_data_type_bytes(MTLDataType t);

/*
 * boot-arg metal_fn_memo (1 by default; metal_fn_memo=0: no memo, the measurement line stays; metal_fn_memo=2: verify).
 * -[_MTLLibrary newFunctionWithName:constantValues:error:] has MTLCompilerService specialise the function at every call
 * (backboardd's worker threads waited a median 80 ms for 62 such requests per run). A call is now keyed by the library, the
 * function's name and the values of every constant the function declares, and a repeated key gets the function made before
 * (retained once more: the method is a "new" one). The key is built only from what has been checked: the declared constants
 * are read from an unspecialised -newFunctionWithName: of the same library (functionConstantsDictionary, sorted by index) and
 * each one's value from the values object through -constantValueWithFunctionConstant:, called only after its type encoding
 * said it takes an object and returns a pointer; a value of a width not known, or a method that is not what is expected, makes
 * the call unkeyable and the base class's call is made as before. Entries hold a retain on their library, so a pointer in a key
 * cannot be taken by another library while the entry lives; the memo is bounded to HM_FN_MEMO_MAX entries (least recently
 * used first) and its lock is never held across a call into Metal. With metal_fn_memo=2 a hit makes the function afresh too
 * and compares name and -specializationAirScript bytes, logs a difference once and returns the fresh function.
 * -newFunctionWithDescriptor:error: and :completionHandler: are timed and memoised the same way (key: name, specializedName,
 * options, constants; a descriptor with binary archives is not keyed; a hit on the handler form runs the handler later on a
 * global queue). The library in a key is its function's AIR (a hash of the unspecialised bitcodeData) when it has one, so
 * library objects of one content share entries; its pointer otherwise.
 * The line, at most once in 5 s per process when something was asked:
 * "fn constants: N calls, D distinct, H memo hits, X ms in the base call (max Y ms)".
 */

enum { HM_K_CONST, HM_K_DESC, HM_K_DASYNC, HM_K_N };   /* the three calls timed: ...constantValues:error:, ...Descriptor:error:, ...Descriptor:completionHandler: */
static unsigned long long hm_fn_kcalls[HM_K_N], hm_fn_kus[HM_K_N], hm_fn_kmax[HM_K_N];
static unsigned long long hm_fn_replay_hits, hm_fn_replay_built, hm_fn_hits, hm_fn_unkeyed, hm_fn_mismatch, hm_fn_verified, hm_fn_declUs, hm_fn_async_a;
static os_unfair_lock hm_fn_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary *hm_fn_table;       /* key bytes (NSData) -> HMFnMemoEntry, under hm_fn_lock */
static NSMutableSet *hm_fn_seen, *hm_fn_seen_nolib;   /* 128-bit hashes of the keys asked (with and without the library), under hm_fn_lock */
static unsigned long long hm_fn_clock;

static int
hm_fn_memo_mode(void)
{
	static int mode = -1;

	if (mode < 0) mode = hm_boot_arg_set("metal_fn_memo=0") ? 0 : hm_boot_arg_set("metal_fn_memo=2") ? 2 : 1;
	return mode;
}

static void
hm_fn_account(int kind, unsigned long long us)
{
	unsigned long long seen = __atomic_load_n(&hm_fn_kmax[kind], __ATOMIC_RELAXED);

	__atomic_fetch_add(&hm_fn_kus[kind], us, __ATOMIC_RELAXED);
	while (us > seen && !__atomic_compare_exchange_n(&hm_fn_kmax[kind], &seen, us, YES, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

/* why a call had no key (the counts go in the line, the first few are said with the function): */
enum { HM_UK_CLASS, HM_UK_NAME, HM_UK_ARCHIVES, HM_UK_DECL, HM_UK_METHOD, HM_UK_WIDTH, HM_UK_WIDE, HM_UK_KEY, HM_UK_N };
static const char *const hm_uk_names[HM_UK_N] = { "class", "name", "archives", "decl", "method", "width", "wide", "key" };
static unsigned long long hm_uk_count[HM_UK_N];

static void hm_fn_uk(int why, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void
hm_fn_uk(int why, const char *name, const char *fmt, ...)
{
	static unsigned told;
	char detail[120];
	va_list ap;

	__atomic_fetch_add(&hm_uk_count[why], 1, __ATOMIC_RELAXED);
	if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) >= 12) return;
	va_start(ap, fmt);
	vsnprintf(detail, sizeof(detail), fmt, ap);
	va_end(ap);
	hm_print("fn constants: unkeyable (%s): %s: %s\n", hm_uk_names[why], name != NULL ? name : "(nil)", detail);
}

/* the bytes of a function constant's value of type T for the key: every scalar and 2 to 4 component vector of 32 bits or less, at the size
 * of its packed form (a 3-component vector is 3 components, not 4); 0 for what is not known */
static unsigned
hm_fn_type_bytes(MTLDataType t)
{
	switch (t) {
	case MTLDataTypeInt3: case MTLDataTypeUInt3: case MTLDataTypeFloat3: return 12;
	case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4: return 16;
	default: return hm_data_type_bytes(t);
	}
}

static void
hm_fn_report(void)
{
	static unsigned long long lastAt, lastCalls;
	unsigned long long now = hm_stitch_now_us(), n[HM_K_N], total = 0, d, d2, entries;
	char extra[640], uk[200] = "";
	size_t used = 0;

	for (int i = 0; i < HM_K_N; i++) {
		n[i] = __atomic_load_n(&hm_fn_kcalls[i], __ATOMIC_RELAXED);
		total += n[i];
	}
	total += __atomic_load_n(&hm_fn_async_a, __ATOMIC_RELAXED);
	if (total == 0 || total == lastCalls || (lastAt != 0 && now - lastAt < 5000000ull)) return;
	lastAt = now;
	lastCalls = total;
	os_unfair_lock_lock(&hm_fn_lock);
	d = [hm_fn_seen count];
	d2 = [hm_fn_seen_nolib count];
	entries = [hm_fn_table count];
	os_unfair_lock_unlock(&hm_fn_lock);
	for (int i = 0; i < HM_UK_N; i++) {
		unsigned long long c = __atomic_load_n(&hm_uk_count[i], __ATOMIC_RELAXED);

		if (c != 0) used += (size_t)snprintf(uk + used, sizeof(uk) - used, "%s%s %llu", used ? ", " : "", hm_uk_names[i], c);
	}
	snprintf(extra, sizeof(extra), " [desc %llu calls %llu ms (max %llu), desc-async %llu calls %llu ms (max %llu), values-async %llu calls, %llu without the library, %llu unkeyable (%s), %llu ms in key lookups, replay hits %llu (built %llu), %llu verified, %llu mismatched, %llu entries%s]",
		 n[HM_K_DESC], __atomic_load_n(&hm_fn_kus[HM_K_DESC], __ATOMIC_RELAXED) / 1000, __atomic_load_n(&hm_fn_kmax[HM_K_DESC], __ATOMIC_RELAXED) / 1000,
		 n[HM_K_DASYNC], __atomic_load_n(&hm_fn_kus[HM_K_DASYNC], __ATOMIC_RELAXED) / 1000, __atomic_load_n(&hm_fn_kmax[HM_K_DASYNC], __ATOMIC_RELAXED) / 1000,
		 __atomic_load_n(&hm_fn_async_a, __ATOMIC_RELAXED), d2, __atomic_load_n(&hm_fn_unkeyed, __ATOMIC_RELAXED), uk,
		 __atomic_load_n(&hm_fn_declUs, __ATOMIC_RELAXED) / 1000, __atomic_load_n(&hm_fn_replay_hits, __ATOMIC_RELAXED), __atomic_load_n(&hm_fn_replay_built, __ATOMIC_RELAXED), __atomic_load_n(&hm_fn_verified, __ATOMIC_RELAXED),
		 __atomic_load_n(&hm_fn_mismatch, __ATOMIC_RELAXED), entries,
		 hm_fn_memo_mode() == 0 ? ", metal_fn_memo=0: off" : hm_fn_memo_mode() == 2 ? ", metal_fn_memo=2: verifying" : "");
	hm_print("fn constants: %llu calls, %llu distinct, %llu memo hits, %llu ms in the base call (max %llu ms)%s\n",
		 n[HM_K_CONST], d, __atomic_load_n(&hm_fn_hits, __ATOMIC_RELAXED), __atomic_load_n(&hm_fn_kus[HM_K_CONST], __ATOMIC_RELAXED) / 1000,
		 __atomic_load_n(&hm_fn_kmax[HM_K_CONST], __ATOMIC_RELAXED) / 1000, extra);
}

/* inserts ADD under KEY (the table made when missing), evicting the least recently used above HM_FN_MEMO_MAX; what leaves
 * is released here, after the lock */
static void
hm_fn_insert(NSData *key, HMFnMemoEntry *add)
{
	NSMutableArray *victims = [NSMutableArray array];

	os_unfair_lock_lock(&hm_fn_lock);
	if (hm_fn_table == nil) hm_fn_table = [[NSMutableDictionary alloc] init];
	add->stamp = ++hm_fn_clock;
	{
		id old = [hm_fn_table objectForKey:key];

		if (old != nil) [victims addObject:old];
	}
	[hm_fn_table setObject:add forKey:key];
	while ([hm_fn_table count] > HM_FN_MEMO_MAX) {
		id oldKey = nil;
		unsigned long long oldest = ~0ull;

		for (id k in hm_fn_table) {
			HMFnMemoEntry *x = [hm_fn_table objectForKey:k];

			if (x->stamp < oldest) {
				oldest = x->stamp;
				oldKey = k;
			}
		}
		if (oldKey == nil) break;
		[victims addObject:[hm_fn_table objectForKey:oldKey]];
		[hm_fn_table removeObjectForKey:oldKey];
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	[victims removeAllObjects];
}

/* a memoised function for KEY, retained, or nil */
static id
hm_fn_lookup(NSData *key)
{
	HMFnMemoEntry *e;
	id hit = nil;
	BOOL replayed = NO;

	os_unfair_lock_lock(&hm_fn_lock);
	e = [hm_fn_table objectForKey:key];
	if (e != nil && e->value != nil) {
		e->stamp = ++hm_fn_clock;
		hit = [e->value retain];
		replayed = e->replayed;
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	if (replayed) __atomic_fetch_add(&hm_fn_replay_hits, 1, __ATOMIC_RELAXED);
	return hit;
}

/* YES when KEY has a function in the memo (the replay's look, which is no use of it) and the table's size */
static BOOL
hm_fn_has(NSData *key, NSUInteger *size)
{
	BOOL has;

	os_unfair_lock_lock(&hm_fn_lock);
	has = [[hm_fn_table objectForKey:key] valueIsSet];
	*size = [hm_fn_table count];
	os_unfair_lock_unlock(&hm_fn_lock);
	return has;
}

static void
hm_fn_store(NSData *key, id library, id function, BOOL replayed)
{
	HMFnMemoEntry *add = [[HMFnMemoEntry alloc] init];

	add->library = [library retain];
	add->value = [function retain];
	add->replayed = replayed;
	hm_fn_insert(key, add);
	[add release];
}

/* The declaration entry of (LIBRARY, NAME): its MTLFunctionConstants sorted by index, and the library's content identity
 * for this function: a 128-bit hash of the unspecialised function's bitcodeData (*AIR; nil when it has none), so that the
 * same function in two library objects made from the same bytes is one key. NIL result, *OK = NO: not usable. */
static NSArray *
hm_fn_declared(id library, NSString *name, BOOL *ok, NSData **air)
{
	uintptr_t ptr = (uintptr_t)library;
	NSMutableData *id_ = [NSMutableData dataWithBytes:"D" length:1];
	NSArray *result = nil;
	NSData *hash = nil;
	HMFnMemoEntry *e;
	unsigned long long t0;

	*ok = NO;
	*air = nil;
	[id_ appendBytes:&ptr length:sizeof(ptr)];
	[id_ appendData:[name dataUsingEncoding:NSUTF8StringEncoding]];
	os_unfair_lock_lock(&hm_fn_lock);
	e = [hm_fn_table objectForKey:id_];
	if (e != nil) {
		e->stamp = ++hm_fn_clock;
		result = [[e->declared retain] autorelease];
		hash = [[e->air retain] autorelease];
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	if (e != nil) {
		*ok = YES;
		*air = hash;
		return result;
	}
	if (hm_orig_fn_name == NULL) return nil;
	t0 = hm_stitch_now_us();
	id fn = hm_orig_fn_name(library, @selector(newFunctionWithName:), name);   /* unspecialised: no compiler */
	NSDictionary *dict = nil;

	if (fn != nil && hm_stitch_returns(fn, @selector(functionConstantsDictionary), '@')) dict = [fn functionConstantsDictionary];
	if (dict != nil && [dict isKindOfClass:[NSDictionary class]]) {
		NSMutableArray *list = [NSMutableArray array];
		BOOL good = YES;

		for (id c in [dict allValues]) {
			if (![c respondsToSelector:@selector(index)] || ![c respondsToSelector:@selector(type)]) good = NO;
			[list addObject:c];
		}
		if (good) {
			[list sortUsingComparator:^NSComparisonResult(id a, id b) {
				NSUInteger x = [(MTLFunctionConstant *)a index], y = [(MTLFunctionConstant *)b index];
				return x < y ? NSOrderedAscending : x > y ? NSOrderedDescending : NSOrderedSame;
			}];
			result = list;
		}
	}
	if (result != nil) {
		NSData *bitcode = hm_stitch_data_of(hm_stitch_msg(fn, "bitcodeData"));

		if ([bitcode length] != 0) {
			uint64_t h[2];

			stitch_hash([bitcode bytes], [bitcode length], h);
			hash = [NSData dataWithBytes:h length:sizeof(h)];
		}
	}
	[fn release];
	__atomic_fetch_add(&hm_fn_declUs, hm_stitch_now_us() - t0, __ATOMIC_RELAXED);
	if (result == nil) return nil;
	*ok = YES;
	*air = hash;
	{
		HMFnMemoEntry *add = [[HMFnMemoEntry alloc] init];

		add->library = [library retain];
		add->declared = [result copy];
		add->air = [hash retain];
		hm_fn_insert(id_, add);
		[add release];
	}
	return result;
}

enum { HM_FS_AIR, HM_FS_NAME, HM_FS_SPEC, HM_FS_CONSTS, HM_FS_N };   /* why a call was not recorded as a recipe */
static const char *const hm_fs_names[HM_FS_N] = { "noair", "name", "spec", "constants" };
static unsigned long long hm_fs_count[HM_FS_N];

/* The key of the call into KEY / NOLIB (the same without the library's identity, for the distinct count); NO when the
 * values cannot be read with certainty. The library's identity is the hash of the function's AIR when it has one (two
 * library objects of one content share entries), its pointer otherwise (the entry's retain keeps the pointer's owner).
 * DESC: a descriptor's call (SPEC its specializedName, OPTIONS its options) rather than the name's. */
static BOOL
hm_fn_key(id library, NSString *name, id values, BOOL desc, NSString *spec, NSUInteger options, struct stitch_key *key, struct stitch_key *nolib, struct fn_recipe *rec)
{
	SEL valueSel = sel_getUid("constantValueWithFunctionConstant:");
	BOOL ok = NO, usable = YES;
	NSData *air = nil;
	NSArray *declared = hm_fn_declared(library, name, &ok, &air);
	const char *utf8 = [name UTF8String];

	if (!ok || utf8 == NULL) {
		hm_fn_uk(HM_UK_DECL, utf8, "no usable declaration (the library has no such function, or its constants dictionary is not usable)");
		return NO;
	}
	if ([declared count] != 0 && values != nil) {
		/* the method must take (id) and return a pointer, or it is not called */
		Method m = class_getInstanceMethod(object_getClass(values), valueSel);
		char arg[16] = "";

		if (m == NULL || method_getNumberOfArguments(m) != 3) usable = NO;
		else {
			method_getArgumentType(m, 2, arg, sizeof(arg));
			if (arg[0] != '@' || !hm_stitch_returns(values, valueSel, '^')) usable = NO;
		}
	}
	if (!usable) {
		hm_fn_uk(HM_UK_METHOD, utf8, "constantValueWithFunctionConstant: on %s is not (id) -> pointer", class_getName(object_getClass(values)));
		return NO;
	}
	stitch_fn_key_begin(key, air != nil ? 0 : (uintptr_t)library, utf8);
	stitch_fn_key_begin(nolib, 0, utf8);
	/* the recipe the replay can rebuild this call from (only the constants given are kept): only for a function with an AIR
	 * identity and a short name, with at most FN_RECIPE_CONSTS constants given; the reason is counted when there is none */
	memset(rec, 0, sizeof(*rec));
	rec->kind = desc ? 1 : 0;
	if (air == nil || [air length] != sizeof(rec->air)) {
		rec->kind = 0xff;
		__atomic_fetch_add(&hm_fs_count[HM_FS_AIR], 1, __ATOMIC_RELAXED);
	} else if (strlen(utf8) >= FN_RECIPE_NAME) {
		rec->kind = 0xff;
		__atomic_fetch_add(&hm_fs_count[HM_FS_NAME], 1, __ATOMIC_RELAXED);
	} else if (strlen([spec UTF8String] ?: "") >= FN_RECIPE_NAME) {
		rec->kind = 0xff;
		__atomic_fetch_add(&hm_fs_count[HM_FS_SPEC], 1, __ATOMIC_RELAXED);
	} else if ([declared count] > 255) {
		rec->kind = 0xff;
		__atomic_fetch_add(&hm_fs_count[HM_FS_CONSTS], 1, __ATOMIC_RELAXED);
	}
	if (rec->kind != 0xff) {
		memcpy(rec->air, [air bytes], sizeof(rec->air));
		strcpy(rec->name, utf8);
		if (spec != nil) strcpy(rec->spec, [spec UTF8String]);
		rec->options = options;
		rec->ndecl = (uint8_t)[declared count];
	}
	stitch_key_str(key, air != nil ? "air" : "ptr");
	if (air != nil) stitch_key_bytes(key, [air bytes], [air length]);
	for (id c in declared) {
		const void *v = NULL;
		unsigned bytes = hm_fn_type_bytes((MTLDataType)[(MTLFunctionConstant *)c type]);

		if (bytes == 0) {
			hm_fn_uk(HM_UK_WIDTH, utf8, "constant %lu of data type %lu: width not known", (unsigned long)[(MTLFunctionConstant *)c index], (unsigned long)[(MTLFunctionConstant *)c type]);
			return NO;
		}
		if (bytes > 16) {
			hm_fn_uk(HM_UK_WIDE, utf8, "constant %lu of data type %lu: %u bytes", (unsigned long)[(MTLFunctionConstant *)c index], (unsigned long)[(MTLFunctionConstant *)c type], bytes);
			return NO;
		}
		if (values != nil) v = ((const void *(*)(id, SEL, id))objc_msgSend)(values, valueSel, c);
		if (rec->kind != 0xff && v != NULL) {
			NSUInteger index = [(MTLFunctionConstant *)c index], type = [(MTLFunctionConstant *)c type];

			if (rec->nconst >= FN_RECIPE_CONSTS || index > 65535 || type > 65535) {
				rec->kind = 0xff;
				__atomic_fetch_add(&hm_fs_count[HM_FS_CONSTS], 1, __ATOMIC_RELAXED);
			} else {
				struct fn_recipe_const *rc = &rec->c[rec->nconst++];

				rc->index = (uint16_t)index;
				rc->type = (uint16_t)type;
				rc->length = (uint8_t)bytes;
				memcpy(rc->bytes, v, bytes);
			}
		}
		if (stitch_fn_key_value(key, [(MTLFunctionConstant *)c index], [(MTLFunctionConstant *)c type], v, bytes) != 0 ||
		    stitch_fn_key_value(nolib, [(MTLFunctionConstant *)c index], [(MTLFunctionConstant *)c type], v, bytes) != 0) {
			hm_fn_uk(HM_UK_KEY, utf8, "key refused a value");
			return NO;
		}
	}
	if (desc) {
		stitch_key_str(key, "desc");
		stitch_key_str(key, [spec UTF8String]);
		stitch_key_u64(key, options);
		stitch_key_str(nolib, "desc");
		stitch_key_str(nolib, [spec UTF8String]);
		stitch_key_u64(nolib, options);
	}
	return !key->failed && !nolib->failed;
}

/*
 * The specialisation replay (boot-arg metal_fn_replay, on when metal_fn_memo is on; metal_fn_replay=0: off). Metal's first
 * specialisation of a function is MTLCompilerService's work, seconds of it per boot for the same functions (backboardd waited
 * 24 s in a run). Every call that returned a function is recorded as a recipe (stitch_cache.h: struct fn_recipe) in
 * HAKIOS_METAL_CACHE/functions/PROCESS.list, rewritten 5 s after a change; the next boot, the first time a process sees a
 * library, a serial utility-priority queue rebuilds the recipes whose function (name and AIR hash) that library has: with
 * public API (MTLFunctionConstantValues setConstantValue:, MTLFunctionDescriptor), through the ORIGINAL stock method, so that
 * what the memo gets is a real function of Apple's own path. A recipe whose key the memo has is skipped; the replay stops
 * 16 entries short of the memo's bound. A live call that asks for a key being built may build it too (duplicate work, never
 * a wrong answer). Verification (metal_fn_memo=2) compares hits on replayed entries as on any other.
 */
static struct fn_recipe *hm_fr_list;
static uint32_t hm_fr_n;
static NSMutableArray *hm_fr_keys;          /* per slot: the key's NSData once a call or the replay computed it, else NSNull */
static NSMutableDictionary *hm_fr_index;    /* key -> NSNumber slot */
static BOOL hm_fr_dirty, hm_fr_scheduled;
static char hm_fr_process[64];
static NSMutableDictionary *hm_fn_inflight;     /* key -> dispatch_group of the build in flight (live or replay), under hm_fn_lock */
static NSMutableSet *hm_fn_inflight_replay;     /* of those, the keys the replay is building */
static NSMutableSet *hm_fr_done;                /* keys the replay has been through (built, skipped or failed) */
static NSMutableIndexSet *hm_fr_touched;        /* slots a live call used in this boot (their seq is this boot's) */
static uint32_t hm_fr_seqno;
static unsigned long long hm_fn_start_us;

/* seconds since the plug-in was loaded (the process's start, near enough) */
static double
hm_fn_since(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{ hm_fn_start_us = hm_stitch_now_us(); });
	return (double)(hm_stitch_now_us() - hm_fn_start_us) / 1e6;
}

/* a build of KEY is begun: the group to wait on when another is building it (*OWNER NO, the group retained: release it), or
 * a new one this call now owns (*OWNER YES; hm_fn_end when it is made) */
static NSMutableDictionary *hm_fn_inflight_at;   /* key -> when it began (a build whose owner never ended is not waited for after 15 s) */

static dispatch_group_t
hm_fn_begin(NSData *key, BOOL replay, BOOL *owner)
{
	dispatch_group_t g;
	unsigned long long now = hm_stitch_now_us();

	os_unfair_lock_lock(&hm_fn_lock);
	if (hm_fn_inflight == nil) {
		hm_fn_inflight = [[NSMutableDictionary alloc] init];
		hm_fn_inflight_replay = [[NSMutableSet alloc] init];
		hm_fn_inflight_at = [[NSMutableDictionary alloc] init];
	}
	g = [hm_fn_inflight objectForKey:key];
	if (g != nil && now - [[hm_fn_inflight_at objectForKey:key] unsignedLongLongValue] > 15000000ull) {
		dispatch_group_leave(g);   /* (stale: its waiters go free, its owner's end finds another group and does nothing) */
		[hm_fn_inflight removeObjectForKey:key];
		[hm_fn_inflight_replay removeObject:key];
		g = nil;
	}
	*owner = g == nil;
	if (g == nil) {
		g = dispatch_group_create();
		dispatch_group_enter(g);
		[hm_fn_inflight setObject:g forKey:key];
		[hm_fn_inflight_at setObject:@(now) forKey:key];
		if (replay) [hm_fn_inflight_replay addObject:key];
		[g release];   /* (the dictionary has it) */
	}
	[g retain];
	os_unfair_lock_unlock(&hm_fn_lock);
	return g;
}

static void
hm_fn_end(NSData *key, dispatch_group_t g)
{
	BOOL mine;

	os_unfair_lock_lock(&hm_fn_lock);
	mine = [hm_fn_inflight objectForKey:key] == g;
	if (mine) {
		[hm_fn_inflight removeObjectForKey:key];
		[hm_fn_inflight_replay removeObject:key];
		[hm_fn_inflight_at removeObjectForKey:key];
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	if (mine) dispatch_group_leave(g);
	[g release];
}

/* waits for the build GROUP is of, at most 5 s */
static void
hm_fn_wait(dispatch_group_t g)
{
	dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
	[g release];
}

static BOOL
hm_fn_replay_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_fn_memo_mode() != 0 && !hm_boot_arg_set("metal_fn_replay=0") ? 1 : 0;
	return on;
}

static dispatch_queue_t
hm_fr_queue(void)
{
	static dispatch_queue_t q;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		q = dispatch_queue_create("hakios.fn-replay", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	});
	return q;
}

/* the functions directory (NULL: no cache directory, nothing is recorded or replayed); loads the file once */
static const char *
hm_fr_dir(void)
{
	static char dir[512];
	static BOOL ok;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		struct fn_recipe *list = NULL;
		uint32_t n = 0, kept = 0;
		const char *why = "";
		const char *prog = getprogname();
		/* boot-arg metal_fn_age=N (default FN_RECIPE_MAX_AGE, 0: no ageing): the boots a recipe may go unused before it is dropped;
		 * with 0 a recipe stays within one OS build (the file's build header makes a new build start fresh) and only a full
		 * store (FN_RECIPE_MAX) replaces the one unused longest */
		unsigned maxAge = FN_RECIPE_MAX_AGE;

		if (hm_boot_arg_set("metal_fn_age=")) maxAge = hm_boot_arg_uint("metal_fn_age=");

		ok = hm_fn_replay_on() && prog != NULL && stitch_cache_subdir(getenv("HAKIOS_METAL_CACHE"), "functions", dir, sizeof(dir)) == 0;
		if (!ok) return;
		strlcpy(hm_fr_process, prog, sizeof(hm_fr_process));
		hm_fr_list = (struct fn_recipe *)calloc(FN_RECIPE_MAX, sizeof(struct fn_recipe));
		hm_fr_keys = [[NSMutableArray alloc] init];
		hm_fr_index = [[NSMutableDictionary alloc] init];
		if (hm_fr_list == NULL) {
			ok = NO;
			return;
		}
		if (fn_recipes_load(dir, hm_fr_process, hm_stitch_os_build(), &list, &n, &why) == 0) {
			for (uint32_t i = 0; i < n; i++) {
				if (list[i].age < 255) list[i].age++;   /* (saturating: the order of disuse is what the full store replaces by) */
				if (maxAge != 0 && list[i].age >= maxAge) continue;   /* not used by a live call for metal_fn_age boots */
				hm_fr_list[kept++] = list[i];
				[hm_fr_keys addObject:[NSNull null]];
			}
			free(list);
			hm_fr_n = kept;
			hm_print("fn replay: %u recipes recorded by earlier boots (%u dropped as unused; %s)\n", kept, n - kept,
				 maxAge != 0 ? "metal_fn_age" : "no ageing within this OS build");
		} else if (strcmp(why, "nofile") != 0) {
			hm_print("fn replay: recipes not used: %s\n", why);
		}
	});
	return ok ? dir : NULL;
}

/* a live call used RECIPE (whose key is KEY): it is kept (age 0), or added; saved a little later */
static void
hm_fr_touch(NSData *key, NSData *recipe)
{
	const struct fn_recipe *rec;
	NSNumber *at;
	BOOL schedule = NO;

	if (key == nil || [recipe length] != sizeof(struct fn_recipe) || hm_fr_dir() == NULL) return;
	rec = (const struct fn_recipe *)[recipe bytes];
	if (rec->kind == 0xff) return;
	os_unfair_lock_lock(&hm_fn_lock);
	at = [hm_fr_index objectForKey:key];
	if (at == nil) {
		uint32_t i;

		for (i = 0; i < hm_fr_n; i++) {
			if (fn_recipe_same(&hm_fr_list[i], rec)) break;
		}
		if (i == hm_fr_n) {
			if (hm_fr_n < FN_RECIPE_MAX) {
				hm_fr_n++;
				[hm_fr_keys addObject:[NSNull null]];
			} else {   /* full: the longest unused one goes */
				uint32_t worst = 0;

				for (uint32_t j = 1; j < hm_fr_n; j++) {
					if (hm_fr_list[j].age > hm_fr_list[worst].age) worst = j;
				}
				i = worst;
				if ([hm_fr_keys[i] isKindOfClass:[NSData class]]) [hm_fr_index removeObjectForKey:hm_fr_keys[i]];
			}
			hm_fr_list[i] = *rec;
			hm_fr_list[i].age = 0;
			hm_fr_dirty = YES;
		}
		hm_fr_keys[i] = key;
		[hm_fr_index setObject:@(i) forKey:key];
		at = @(i);
		[hm_fr_touched removeIndex:i];
	}
	if (hm_fr_touched == nil) hm_fr_touched = [[NSMutableIndexSet alloc] init];
	if (![hm_fr_touched containsIndex:[at unsignedIntValue]]) {   /* first use in this boot: its place in the order of use */
		[hm_fr_touched addIndex:[at unsignedIntValue]];
		hm_fr_list[[at unsignedIntValue]].seq = ++hm_fr_seqno;
		hm_fr_dirty = YES;
	}
	if (hm_fr_list[[at unsignedIntValue]].age != 0) {
		hm_fr_list[[at unsignedIntValue]].age = 0;
		hm_fr_dirty = YES;
	}
	if (hm_fr_dirty && !hm_fr_scheduled) schedule = hm_fr_scheduled = YES;
	os_unfair_lock_unlock(&hm_fn_lock);
	if (schedule) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), hm_fr_queue(), ^{
			struct fn_recipe *copy;
			uint32_t n;

			os_unfair_lock_lock(&hm_fn_lock);
			hm_fr_dirty = hm_fr_scheduled = NO;
			n = hm_fr_n;
			copy = (struct fn_recipe *)malloc((n != 0 ? n : 1) * sizeof(*copy));
			if (copy != NULL) memcpy(copy, hm_fr_list, (size_t)n * sizeof(*copy));
			os_unfair_lock_unlock(&hm_fn_lock);
			if (copy != NULL) {
				char why[120] = "";
				size_t used = 0;
				int rc = fn_recipes_save(hm_fr_dir(), hm_fr_process, hm_stitch_os_build(), copy, n);

				for (int i = 0; i < HM_FS_N; i++) {
					unsigned long long c = __atomic_load_n(&hm_fs_count[i], __ATOMIC_RELAXED);

					if (c != 0) used += (size_t)snprintf(why + used, sizeof(why) - used, "%s%s %llu", used ? ", " : "", hm_fs_names[i], c);
				}
				if (rc != 0) hm_print("fn replay: the recipes could not be written (errno %d)\n", errno);
				else hm_print("fn replay: wrote %u recipes (not recorded: %s)\n", n, used != 0 ? why : "none");
			}
			free(copy);
		});
	}
}

static void hm_fn_replay_seen(id library);

/* the key's bytes (nil, counted, when not keyable) of a call, and the distinct counts noted */
static NSData *
hm_fn_make_key(id library, NSString *name, id values, BOOL desc, NSString *spec, NSUInteger options, NSData **recipe)
{
	struct stitch_key key, nolib;
	struct fn_recipe rec;
	NSData *data = nil;

	if (recipe != NULL) {   /* (a live call: the replay asks for no recipe) */
		*recipe = nil;
		hm_fn_replay_seen(library);
	}
	stitch_key_init(&key);
	stitch_key_init(&nolib);
	if (name != nil && hm_fn_key(library, name, values, desc, spec, options, &key, &nolib, &rec)) {
		uint64_t h[2], g[2];
		NSData *a, *b;

		data = [NSData dataWithBytes:key.bytes length:key.length];
		if (recipe != NULL) *recipe = [NSData dataWithBytes:&rec length:sizeof(rec)];
		if (recipe == NULL) {
			stitch_key_free(&key);
			stitch_key_free(&nolib);
			return data;   /* (the replay: no counts) */
		}
		stitch_hash(key.bytes, key.length, h);
		stitch_hash(nolib.bytes, nolib.length, g);
		a = [NSData dataWithBytes:h length:sizeof(h)];
		b = [NSData dataWithBytes:g length:sizeof(g)];
		os_unfair_lock_lock(&hm_fn_lock);
		if (hm_fn_seen == nil) {
			hm_fn_seen = [[NSMutableSet alloc] init];
			hm_fn_seen_nolib = [[NSMutableSet alloc] init];
		}
		if ([hm_fn_seen count] < 50000) [hm_fn_seen addObject:a];
		if ([hm_fn_seen_nolib count] < 50000) [hm_fn_seen_nolib addObject:b];
		os_unfair_lock_unlock(&hm_fn_lock);
	} else if (recipe != NULL) {
		__atomic_fetch_add(&hm_fn_unkeyed, 1, __ATOMIC_RELAXED);
	}
	stitch_key_free(&key);
	stitch_key_free(&nolib);
	return data;
}

static BOOL
hm_fn_same(id a, id b)
{
	NSData *x = hm_stitch_data_of(hm_stitch_msg(a, "specializationAirScript")), *y = hm_stitch_data_of(hm_stitch_msg(b, "specializationAirScript"));
	NSString *n = [a name], *m = [b name];

	return (n == m || [n isEqualToString:m]) && (x == y || [x isEqualToData:y]);
}

/* why a live specialisation took the compiler (for the "fn slow" line), looked at before the call */
static const char *
hm_fr_why(NSData *key, NSData *recipe)
{
	const struct fn_recipe *rec = [recipe length] == sizeof(struct fn_recipe) ? (const struct fn_recipe *)[recipe bytes] : NULL;
	const char *why = "not-recorded";

	if (!hm_fn_replay_on()) return "replay-off";
	if (key == nil || rec == NULL || rec->kind == 0xff) return "not-recorded";
	os_unfair_lock_lock(&hm_fn_lock);
	if ([hm_fn_inflight_replay containsObject:key]) why = "replay-inflight";
	else if ([hm_fr_done containsObject:key]) why = "replay-done-miss";
	else if ([hm_fr_index objectForKey:key] != nil) why = "live-repeat";   /* a live call made it earlier in this boot, and it left the memo */
	else {
		for (uint32_t i = 0; i < hm_fr_n; i++) {
			if (fn_recipe_same(&hm_fr_list[i], rec)) {
				why = "replay-pending";
				break;
			}
		}
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	return why;
}

/* The window server's frame-stall log: what the synchronous specialisation (-newFunctionWithDescriptor:error:, constants) and the
 * pipeline builds cost in each 5 s, and on which thread. A call that blocks the render thread (or the main one) is a frame
 * pause, and "fn slow" lines alone (the first 60 of a process) left everything after them unseen. Logging only: nothing here
 * changes what a call does. A window opens at the first such call and is written 5 s later by a timer (a window with no
 * call writes nothing):
 *   HakiosMetal[backboardd N]: in 5 s: desc +X ms (n calls, max Y ms, thread main|other|main+other[ maxthr=NAME]), pipelines +Z ms
 *   (n built, max W ms, thread ...) t=SECONDS            (values +V ms (...) too when the constants calls cost anything)
 * Default: backboardd only; boot-arg metal_fn_win=0 turns it off, metal_fn_win=2 writes it in every process. "main" is the
 * process's main thread (pthread_main_np), "other" any other (backboardd's render thread is one); maxthr is the name
 * the thread of the longest call gave itself. */
enum { HM_WIN_DESC, HM_WIN_VALUES, HM_WIN_PIPE, HM_WIN_N };
static struct {
	os_unfair_lock lock;
	BOOL open;
	unsigned long long us[HM_WIN_N], max[HM_WIN_N];
	unsigned n[HM_WIN_N], nMain[HM_WIN_N];
	char maxThread[HM_WIN_N][20];
} hm_win = { .lock = OS_UNFAIR_LOCK_INIT };

static int
hm_win_mode(void)
{
	static int mode = -1;

	if (mode < 0) mode = hm_boot_arg_set("metal_fn_win=0") ? 0 : hm_boot_arg_set("metal_fn_win=2") ? 2 : strcmp(getprogname(), "backboardd") == 0 ? 1 : 0;
	return mode;
}

static const char *
hm_win_thr(unsigned n, unsigned nMain)
{
	return nMain == 0 ? "other" : nMain == n ? "main" : "main+other";
}

static void
hm_win_flush(void)
{
	unsigned long long us[HM_WIN_N], max[HM_WIN_N];
	unsigned n[HM_WIN_N], nMain[HM_WIN_N];
	char maxThread[HM_WIN_N][20];
	size_t used = 0;

	os_unfair_lock_lock(&hm_win.lock);
	memcpy(us, hm_win.us, sizeof(us));
	memcpy(max, hm_win.max, sizeof(max));
	memcpy(n, hm_win.n, sizeof(n));
	memcpy(nMain, hm_win.nMain, sizeof(nMain));
	memcpy(maxThread, hm_win.maxThread, sizeof(maxThread));
	memset(hm_win.us, 0, sizeof(hm_win.us));
	memset(hm_win.max, 0, sizeof(hm_win.max));
	memset(hm_win.n, 0, sizeof(hm_win.n));
	memset(hm_win.nMain, 0, sizeof(hm_win.nMain));
	memset(hm_win.maxThread, 0, sizeof(hm_win.maxThread));
	hm_win.open = NO;
	os_unfair_lock_unlock(&hm_win.lock);
	static const char *const names[HM_WIN_N] = { "desc", "values", "pipelines" };
	char text[600] = "", one[200];

	for (int k = 0; k < HM_WIN_N; k++) {
		if (n[k] == 0) continue;
		snprintf(one, sizeof(one), "%s%s +%llu ms (%u %s, max %llu ms, thread %s%s%s)", used ? ", " : "", names[k], us[k] / 1000, n[k],
			 k == HM_WIN_PIPE ? "built" : "calls", max[k] / 1000, hm_win_thr(n[k], nMain[k]), maxThread[k][0] ? " maxthr=" : "", maxThread[k]);
		used += (size_t)snprintf(text + used, sizeof(text) - used, "%s", one);
		if (used >= sizeof(text)) used = sizeof(text) - 1;
	}
	if (used != 0) hm_print("in 5 s: %s t=%.1f\n", text, hm_fn_since());
}

/* a call of KIND (HM_WIN_*) that took US, on this thread */
static void
hm_win_note(int kind, unsigned long long us)
{
	BOOL isMain, arm = NO;
	char name[20] = "";

	if (hm_win_mode() == 0) return;
	isMain = pthread_main_np() != 0;
	if (!isMain) pthread_getname_np(pthread_self(), name, sizeof(name));
	os_unfair_lock_lock(&hm_win.lock);
	if (!hm_win.open) {
		hm_win.open = YES;
		arm = YES;
	}
	hm_win.us[kind] += us;
	hm_win.n[kind]++;
	if (isMain) hm_win.nMain[kind]++;
	if (us > hm_win.max[kind]) {
		hm_win.max[kind] = us;
		memcpy(hm_win.maxThread[kind], name, sizeof(name));
	}
	os_unfair_lock_unlock(&hm_win.lock);
	if (arm) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hm_win_flush(); });
	}
}

/* a live call that went to the compiler and took over 30 ms: "fn slow: NAME ms=X path=... t=SECONDS why=... thread=main|other[:NAME]"
 * (6 a 5 s window, not 60 a process: a later burst is told too; the first line after a window that held back some says how many) */
static void
hm_fn_slow(NSString *name, unsigned long long us, const char *path, const char *why)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	static unsigned long long windowAt;
	static unsigned told, held;
	unsigned long long now = hm_stitch_now_us();
	unsigned skipped = 0;
	char thread[40] = "main";

	if (us < 30000) return;
	os_unfair_lock_lock(&lock);
	if (windowAt == 0 || now - windowAt >= 5000000ull) {
		windowAt = now;
		skipped = held;
		told = held = 0;
	}
	if (told >= 6) {
		held++;
		os_unfair_lock_unlock(&lock);
		return;
	}
	told++;
	os_unfair_lock_unlock(&lock);
	if (!pthread_main_np()) {
		char tn[20] = "";

		pthread_getname_np(pthread_self(), tn, sizeof(tn));
		snprintf(thread, sizeof(thread), "other%s%s", tn[0] ? ":" : "", tn);
	}
	if (skipped != 0) hm_print("fn slow: %u more lines held back in the last 5 s window\n", skipped);
	hm_print("fn slow: %s ms=%llu path=%s t=%.1f why=%s thread=%s\n", [name UTF8String], us / 1000, path, hm_fn_since(), why, thread);
}

/* The synchronous call of KIND through the memo: a hit is the function kept (mode 1), the base call CALL's answer is kept
 * (modes 1 and 2); mode 2 makes the base call on a hit too and compares. CALL is timed here. */
static id
hm_fn_run(id self, NSData *keyData, NSData *recipe, NSString *name, int kind, id (^call)(void))
{
	int mode = hm_fn_memo_mode();
	id hit = nil, f;
	unsigned long long t0, us;
	BOOL owner = NO;
	dispatch_group_t group = nil;
	const char *why = "";

	if (keyData != nil && mode != 0 && (hit = hm_fn_lookup(keyData)) != nil && mode == 1) {
		__atomic_fetch_add(&hm_fn_hits, 1, __ATOMIC_RELAXED);
		hm_fr_touch(keyData, recipe);
		hm_fn_report();
		return hit;
	}
	if (hit == nil && keyData != nil && mode != 0) {
		why = hm_fr_why(keyData, recipe);
		group = hm_fn_begin(keyData, NO, &owner);
		if (!owner) {   /* another thread, or the replay, is making this very function: wait for it (5 s at most) */
			hm_fn_wait(group);
			group = nil;
			if ((hit = hm_fn_lookup(keyData)) != nil && mode == 1) {
				__atomic_fetch_add(&hm_fn_hits, 1, __ATOMIC_RELAXED);
				hm_fr_touch(keyData, recipe);
				hm_fn_report();
				return hit;
			}
		}
	} else if (hit == nil) {
		why = hm_fr_why(keyData, recipe);
	}
	t0 = hm_stitch_now_us();
	f = call();
	us = hm_stitch_now_us() - t0;
	hm_fn_account(kind, us);
	hm_win_note(kind == HM_K_CONST ? HM_WIN_VALUES : HM_WIN_DESC, us);
	if (hit == nil) hm_fn_slow(name, us, kind == HM_K_CONST ? "values" : "desc", why);
	if (hit != nil) {   /* mode 2 */
		__atomic_fetch_add(&hm_fn_verified, 1, __ATOMIC_RELAXED);
		if (f != nil && !hm_fn_same(hit, f)) {
			__atomic_fetch_add(&hm_fn_mismatch, 1, __ATOMIC_RELAXED);
			HM_ONCE("fn constants: memo mismatch for %s: the memoised function's name or specializationAirScript differs from a fresh one (fresh returned)\n", [name UTF8String]);
			hm_fn_store(keyData, self, f, NO);
		}
		[hit release];
	} else if (f != nil && keyData != nil && mode != 0) {
		hm_fn_store(keyData, self, f, NO);
	}
	if (owner) hm_fn_end(keyData, group);
	if (f != nil) hm_fr_touch(keyData, recipe);
	hm_fn_report();
	return f;
}

static id
hm_fn_constants(id self, SEL sel, NSString *name, MTLFunctionConstantValues *values, NSError **error)
{
	NSData *keyData, *recipe;

	__atomic_fetch_add(&hm_fn_kcalls[HM_K_CONST], 1, __ATOMIC_RELAXED);
	keyData = hm_fn_make_key(self, name, values, NO, nil, 0, &recipe);
	return hm_fn_run(self, keyData, recipe, name, HM_K_CONST, ^id{ return hm_fn_constants_stock(self, sel, name, values, error); });
}

/* A MTLFunctionDescriptor read with its public getters (name, specializedName, options, constantValues, binaryArchives); a
 * descriptor with binary archives, or one that is not what it should be, has no key (nil). *NAME its name. */
static NSData *
hm_fn_desc_key(id library, id descriptor, NSString **name, NSData **recipe)
{
	*name = nil;
	*recipe = nil;
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLFunctionDescriptor class]]) {
		__atomic_fetch_add(&hm_fn_unkeyed, 1, __ATOMIC_RELAXED);
		hm_fn_uk(HM_UK_CLASS, NULL, "descriptor class %s", descriptor != nil ? class_getName([descriptor class]) : "(nil)");
		return nil;
	}
	*name = [descriptor name];
	if (*name == nil) {
		__atomic_fetch_add(&hm_fn_unkeyed, 1, __ATOMIC_RELAXED);
		hm_fn_uk(HM_UK_NAME, NULL, "descriptor has no name");
		return nil;
	}
	/* (binary archives only let Metal skip compiling: the function is the same specialisation, so they are not in the key;
	 * a hit is returned without them, the replay builds without them) */
	return hm_fn_make_key(library, *name, [descriptor constantValues], YES, [descriptor specializedName] ?: @"", (NSUInteger)[descriptor options], recipe);
}

/* The other ways to the same service. -newFunctionWithDescriptor:error: is timed and memoised like the constants' call;
 * -newFunctionWithDescriptor:completionHandler: is timed from the call until its handler runs (the handler wrapped), and a
 * memo hit (mode 1) runs the handler later on a global queue, never inside the call; modes 0 and 2 serve no hit from it (2
 * only stores); the values-and-handler form is only counted. */
static void (*hm_orig_async_a)(id, SEL, NSString *, id, id);
static void (*hm_orig_async_b)(id, SEL, id, id);
static id (*hm_orig_async_c)(id, SEL, id, NSError **);

static void
hm_async_a(id self, SEL sel, NSString *name, id values, id handler)
{
	__atomic_fetch_add(&hm_fn_async_a, 1, __ATOMIC_RELAXED);
	hm_orig_async_a(self, sel, name, values, handler);
	hm_fn_report();
}

/* the base class's completion-handler call, its handler wrapped: the time is taken, the function kept in the memo, the build
 * (OWNER: this call's) ended */
static void
hm_fn_async_base(id self, SEL sel, id descriptor, void (^handler)(id, NSError *), NSData *keyData, NSData *recipe, int mode, BOOL owner,
		 dispatch_group_t group, NSString *name, const char *why)
{
	unsigned long long t0 = hm_stitch_now_us();

	hm_orig_async_b(self, sel, descriptor, ^(id function, NSError *error) {
		unsigned long long us = hm_stitch_now_us() - t0;

		hm_fn_account(HM_K_DASYNC, us);
		hm_fn_slow(name, us, "desc-async", why);
		if (function != nil && keyData != nil && mode != 0) {
			hm_fn_store(keyData, self, function, NO);
			hm_fr_touch(keyData, recipe);
		}
		if (owner) hm_fn_end(keyData, group);
		handler(function, error);
	});
}

static void
hm_async_b(id self, SEL sel, id descriptor, void (^handler)(id, NSError *))
{
	NSString *name;
	NSData *keyData, *recipe;
	int mode = hm_fn_memo_mode();

	__atomic_fetch_add(&hm_fn_kcalls[HM_K_DASYNC], 1, __ATOMIC_RELAXED);
	keyData = hm_fn_desc_key(self, descriptor, &name, &recipe);
	if (handler == nil) {
		hm_orig_async_b(self, sel, descriptor, handler);
		hm_fn_report();
		return;
	}
	if (keyData != nil && mode == 1) {
		id hit = hm_fn_lookup(keyData);

		if (hit != nil) {
			__atomic_fetch_add(&hm_fn_hits, 1, __ATOMIC_RELAXED);
			hm_fr_touch(keyData, recipe);
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				handler(hit, nil);
				[hit release];
			});
			hm_fn_report();
			return;
		}
	}
	if (keyData != nil && mode != 0) {
		BOOL owner;
		const char *why = hm_fr_why(keyData, recipe);
		dispatch_group_t group = hm_fn_begin(keyData, NO, &owner);

		if (!owner) {   /* someone is making it: the handler runs when that is done (or in 5 s, after a build of its own) */
			void (^h)(id, NSError *) = [handler copy];

			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				id hit;

				hm_fn_wait(group);
				hit = mode == 1 ? hm_fn_lookup(keyData) : nil;
				if (hit != nil) {
					__atomic_fetch_add(&hm_fn_hits, 1, __ATOMIC_RELAXED);
					hm_fr_touch(keyData, recipe);
					h(hit, nil);
					[hit release];
				} else {
					hm_fn_async_base(self, sel, descriptor, h, keyData, recipe, mode, NO, nil, name, why);
				}
				[h release];
			});
			hm_fn_report();
			return;
		}
		hm_fn_async_base(self, sel, descriptor, handler, keyData, recipe, mode, YES, group, name, why);
		hm_fn_report();
		return;
	}
	hm_fn_async_base(self, sel, descriptor, handler, keyData, recipe, mode, NO, nil, name, hm_fr_why(keyData, recipe));
	hm_fn_report();
}

static id
hm_async_c(id self, SEL sel, id descriptor, NSError **error)
{
	NSString *name;
	NSData *keyData, *recipe;

	__atomic_fetch_add(&hm_fn_kcalls[HM_K_DESC], 1, __ATOMIC_RELAXED);
	keyData = hm_fn_desc_key(self, descriptor, &name, &recipe);
	return hm_fn_run(self, keyData, recipe, name, HM_K_DESC, ^id{ return hm_orig_async_c(self, sel, descriptor, error); });
}

/* the libraries a replay pass was started for (at most 16 per process, each retained for the pass) */
static unsigned long long hm_fr_pass_count, hm_fr_total_built, hm_fr_total_us;
static uintptr_t hm_fr_seen_libs[16];
static unsigned hm_fr_seen_n;

static int
hm_fr_by_seq(const void *a, const void *b)
{
	uint32_t x = ((const struct fn_recipe *)a)->seq, y = ((const struct fn_recipe *)b)->seq;

	if (x == 0) x = UINT32_MAX;   /* (unknown order: last) */
	if (y == 0) y = UINT32_MAX;
	return x < y ? -1 : x > y ? 1 : 0;
}

static void hm_pp_prelink(id library);   /* (ccprelink=1) below: the pipelines of earlier boots, linked when a pass ends */

/* One pass over the recipes for LIBRARY, on the replay queue, in the order the earlier boot first used them. The thread asks
 * for QOS_CLASS_USER_INITIATED for the first 3 s of the pass (the first pass at the start of a process is the one the live
 * path is waiting behind, and a request's QoS is what MTLCompilerService serves it at), then QOS_CLASS_UTILITY. */
static void
hm_fn_replay_pass(id library)
{
	struct fn_recipe *list;
	uint32_t n, done = 0;
	unsigned long long t0 = hm_stitch_now_us();
	double began = hm_fn_since();
	unsigned applicable = 0, built = 0, skipped = 0, failed = 0, pass;
	BOOL fast = YES;
	unsigned reported = 0;

	os_unfair_lock_lock(&hm_fn_lock);
	n = hm_fr_n;
	list = (struct fn_recipe *)malloc((n != 0 ? n : 1) * sizeof(*list));
	if (list != NULL) memcpy(list, hm_fr_list, (size_t)n * sizeof(*list));
	pass = (unsigned)hm_fr_pass_count++;
	os_unfair_lock_unlock(&hm_fn_lock);
	if (list == NULL) return;
	qsort(list, n, sizeof(*list), hm_fr_by_seq);
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
	for (uint32_t i = 0; i < n; i++) @autoreleasepool {
		const struct fn_recipe *r = &list[i];
		NSString *name = [NSString stringWithUTF8String:r->name];
		BOOL ok = NO, owner = NO;
		NSData *air = nil, *key;
		NSUInteger size;
		MTLFunctionConstantValues *values;
		NSArray *declared;
		id f = nil;
		NSError *error = nil;
		dispatch_group_t group;

		if (fast && hm_stitch_now_us() - t0 > 3000000ull) {
			fast = NO;
			pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
		}
		if (name == nil || (r->kind == 1 && hm_orig_async_c == NULL)) continue;
		declared = hm_fn_declared(library, name, &ok, &air);
		if (!ok || [air length] != sizeof(r->air) || memcmp([air bytes], r->air, sizeof(r->air)) != 0 || [declared count] != r->ndecl) continue;   /* not this library's function */
		applicable++;
		values = [[[MTLFunctionConstantValues alloc] init] autorelease];
		for (unsigned j = 0; j < r->nconst; j++) {
			[values setConstantValue:r->c[j].bytes type:(MTLDataType)r->c[j].type atIndex:r->c[j].index];
		}
		NSString *spec = [NSString stringWithUTF8String:r->spec] ?: @"";

		key = hm_fn_make_key(library, name, values, r->kind == 1, r->kind == 1 ? spec : nil, r->kind == 1 ? (NSUInteger)r->options : 0, NULL);
		if (key == nil) {
			failed++;
			continue;
		}
		BOOL has = hm_fn_has(key, &size);

		if (size + 16 >= HM_FN_MEMO_MAX) break;   /* (the memo is full: nothing of the live path is to be evicted for this) */
		done++;
		if (has) {
			skipped++;
			goto mark;
		}
		group = hm_fn_begin(key, YES, &owner);
		if (!owner) {   /* a live call is making it right now: not twice */
			[group release];
			skipped++;
			goto mark;
		}
		if (r->kind == 0) {
			f = hm_fn_constants_stock(library, @selector(newFunctionWithName:constantValues:error:), name, values, &error);
		} else {
			MTLFunctionDescriptor *d = [MTLFunctionDescriptor functionDescriptor];

			d.name = name;
			if ([spec length] != 0) d.specializedName = spec;
			d.options = (MTLFunctionOptions)r->options;
			d.constantValues = values;
			f = hm_orig_async_c(library, @selector(newFunctionWithDescriptor:error:), d, &error);
		}
		if (f == nil) {
			failed++;
		} else if (!hm_fn_has(key, &size)) {   /* (a live call may have made it meanwhile: then its entry stays) */
			hm_fn_store(key, library, f, YES);
			built++;
			__atomic_fetch_add(&hm_fn_replay_built, 1, __ATOMIC_RELAXED);
		} else {
			skipped++;
		}
		[f release];
		hm_fn_end(key, group);
		if (f != nil && built % 32 == 0 && built != 0 && built != reported) {
			reported = built;
			hm_print("fn replay: pass %u progress: %u built, %u of %u recipes done, t=%.1f s\n", pass, built, done, n, hm_fn_since());
		}
mark:
		os_unfair_lock_lock(&hm_fn_lock);
		if (hm_fr_done == nil) hm_fr_done = [[NSMutableSet alloc] init];
		[hm_fr_done addObject:key];
		os_unfair_lock_unlock(&hm_fn_lock);
	}
	free(list);
	{
		unsigned long long us = hm_stitch_now_us() - t0;

		__atomic_fetch_add(&hm_fr_total_us, us, __ATOMIC_RELAXED);
		if (pass < 16) {
			hm_print("fn replay: %u recipes for library %p, %u built in %llu ms, %u skipped (already in memo or being made), %u failed (pass %u began t=%.1f s, ended t=%.1f s)\n",
				 applicable, (void *)library, built, us / 1000, skipped, failed, pass, began, hm_fn_since());
		}
	}
	hm_pp_prelink(library);
}

/* the first time a process sees a library (up to 16 of them): a replay pass for it on the replay queue */
static void
hm_fn_replay_seen(id library)
{
	BOOL start = NO;

	if (!hm_fn_replay_on() || hm_fr_dir() == NULL || library == nil) return;
	os_unfair_lock_lock(&hm_fn_lock);
	if (hm_fr_n != 0 && hm_fr_seen_n < 16) {
		start = YES;
		for (unsigned i = 0; i < hm_fr_seen_n; i++) {
			if (hm_fr_seen_libs[i] == (uintptr_t)library) start = NO;
		}
		if (start) hm_fr_seen_libs[hm_fr_seen_n++] = (uintptr_t)library;
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	if (!start) return;
	[library retain];
	dispatch_async(hm_fr_queue(), ^{
		hm_fn_replay_pass(library);
		[library release];
	});
}

static void
hm_fn_async_install(Class library)
{
	(void)hm_fn_since();   /* the clock of the "t=" in the lines starts here */
	Method a = class_getInstanceMethod(library, sel_getUid("newFunctionWithName:constantValues:completionHandler:"));
	Method b = class_getInstanceMethod(library, sel_getUid("newFunctionWithDescriptor:completionHandler:"));
	Method c = class_getInstanceMethod(library, sel_getUid("newFunctionWithDescriptor:error:"));

	if (a != NULL && method_getNumberOfArguments(a) == 5) hm_orig_async_a = (void (*)(id, SEL, NSString *, id, id))method_setImplementation(a, (IMP)hm_async_a);
	if (b != NULL && method_getNumberOfArguments(b) == 4) hm_orig_async_b = (void (*)(id, SEL, id, id))method_setImplementation(b, (IMP)hm_async_b);
	if (c != NULL && method_getNumberOfArguments(c) == 4) hm_orig_async_c = (id (*)(id, SEL, id, NSError **))method_setImplementation(c, (IMP)hm_async_c);
	hm_print("fn constants: async variants on _MTLLibrary: constantValues:completionHandler: %s, descriptor:completionHandler: %s, descriptor:error: %s\n",
		 hm_orig_async_a ? "yes" : "no", hm_orig_async_b ? "yes" : "no", hm_orig_async_c ? "yes" : "no");
}


/* one stitching node (a function node with its arguments and control dependencies, or an input node) as a tree into KEY;
 * NO for what it does not know */
static BOOL
hm_stitch_node_key(struct stitch_key *key, id node, unsigned depth, unsigned *budget)
{
	if (node == nil) return hm_stitch_no(HM_SW_NODE, "a nil node");
	if (depth > 64 || *budget == 0) return hm_stitch_no(HM_SW_KEY, "graph deeper than 64 or over 20000 nodes");
	(*budget)--;
	stitch_key_str(key, class_getName([node class]));
	if ([node respondsToSelector:sel_getUid("argumentIndex")]) {
		stitch_key_str(key, "input");
		stitch_key_u64(key, hm_stitch_msg_uint(node, "argumentIndex"));
		return YES;
	}
	if ([node respondsToSelector:sel_getUid("arguments")] && [node respondsToSelector:sel_getUid("name")]) {
		NSString *name = hm_stitch_msg(node, "name");
		NSArray *arguments = hm_stitch_msg(node, "arguments"), *deps = hm_stitch_msg(node, "controlDependencies");

		if (![name isKindOfClass:[NSString class]]) return hm_stitch_no(HM_SW_NODE, "function node %s has no name string", class_getName([node class]));
		stitch_key_str(key, "function");
		stitch_key_str(key, [name UTF8String]);
		stitch_key_u64(key, [arguments count]);
		for (id a in arguments) {
			if (!hm_stitch_node_key(key, a, depth + 1, budget)) return NO;
		}
		stitch_key_u64(key, [deps count]);
		for (id d in deps) {
			if (!hm_stitch_node_key(key, d, depth + 1, budget)) return NO;
		}
		return YES;
	}
	/* any other node (iOS 27 CoreImage graphs: MTLFunctionStitchingBuiltinThreadPositionInGrid, ...InputBufferAddress,
	 * logs/143256, 144158): described by every field of every class between it and NSObject -- integers, floats and
	 * booleans by value, strings and numbers by value, arrays and other nodes as trees; a field of any other kind (a
	 * pointer, a struct, an object of an unknown class) and the node is refused, so a key never leaves a field out */
	if (strncmp(class_getName([node class]), "MTLFunctionStitching", 20) != 0)
		return hm_stitch_no(HM_SW_NODE, "a %s where a node was expected", class_getName([node class]));
	stitch_key_str(key, "fields");
	for (Class c = [node class]; c != Nil && c != [NSObject class]; c = class_getSuperclass(c)) {
		unsigned count = 0;
		Ivar *ivars = class_copyIvarList(c, &count);

		stitch_key_str(key, class_getName(c));
		stitch_key_u64(key, count);
		for (unsigned i = 0; i < count; i++) {
			const char *type = ivar_getTypeEncoding(ivars[i]), *name = ivar_getName(ivars[i]);
			const char *at = (const char *)(__bridge void *)node + ivar_getOffset(ivars[i]);
			char t = type != NULL ? type[0] : 0;

			stitch_key_str(key, name);
			stitch_key_str(key, type);
			if (t == 'c' || t == 'C' || t == 'B') stitch_key_u64(key, *(const uint8_t *)at);
			else if (t == 's' || t == 'S') stitch_key_u64(key, *(const uint16_t *)at);
			else if (t == 'i' || t == 'I' || t == 'f') stitch_key_u64(key, *(const uint32_t *)at);
			else if (t == 'l' || t == 'L' || t == 'q' || t == 'Q' || t == 'd') stitch_key_u64(key, *(const uint64_t *)at);
			else if (t == '@') {
				id value = object_getIvar(node, ivars[i]);

				if (value == nil) stitch_key_str(key, "nil");
				else if ([value isKindOfClass:[NSString class]]) stitch_key_str(key, [(NSString *)value UTF8String]);
				else if ([value isKindOfClass:[NSNumber class]]) stitch_key_str(key, [[(NSNumber *)value stringValue] UTF8String]);
				else if ([value isKindOfClass:[NSArray class]]) {
					stitch_key_u64(key, [(NSArray *)value count]);
					for (id v in (NSArray *)value) {
						if (!hm_stitch_node_key(key, v, depth + 1, budget)) { free(ivars); return NO; }
					}
				} else if (strncmp(class_getName([value class]), "MTLFunctionStitching", 20) == 0) {
					if (!hm_stitch_node_key(key, value, depth + 1, budget)) { free(ivars); return NO; }
				} else {
					free(ivars);
					return hm_stitch_no(HM_SW_NODE, "node class %s: field %s holds a %s", class_getName([node class]), name, class_getName([value class]));
				}
			} else {
				free(ivars);
				return hm_stitch_no(HM_SW_NODE, "node class %s: field %s of type %s", class_getName([node class]), name, type ? type : "?");
			}
		}
		free(ivars);
	}
	return YES;
}

/* KEY for DESCRIPTOR; NO (the request is then not cached) when it holds something this does not describe in full */
static BOOL
hm_stitch_key_of(struct stitch_key *key, id descriptor)
{
	NSArray *functions = hm_stitch_msg(descriptor, "functions"), *graphs = hm_stitch_msg(descriptor, "functionGraphs");
	NSArray *archives = hm_stitch_msg(descriptor, "binaryArchives");
	unsigned budget = 20000;

	if (![functions isKindOfClass:[NSArray class]] || ![graphs isKindOfClass:[NSArray class]] || [functions count] == 0) {
		return hm_stitch_no(HM_SW_DESC, "descriptor %s: functions %s, functionGraphs %s", class_getName([descriptor class]),
				    functions != nil ? class_getName([functions class]) : "nil", graphs != nil ? class_getName([graphs class]) : "nil");
	}
	if ([archives count] != 0) return hm_stitch_no(HM_SW_ARCHIVES, "%lu binary archives", (unsigned long)[archives count]);
	stitch_key_str(key, "hakios-stitch");
	stitch_key_str(key, STITCH_CACHE_VERSION);
	stitch_key_str(key, hm_stitch_os_build());
	stitch_key_u64(key, hm_stitch_msg_uint(descriptor, "options"));
	stitch_key_u64(key, [functions count]);
	for (id function in functions) {
		NSString *name = hm_stitch_msg(function, "name");
		NSData *air = hm_stitch_msg(function, "bitcodeData");
		id script = hm_stitch_msg(function, "specializationAirScript");   /* (the declared constants are in the AIR; the values are here) */
		NSData *values = hm_stitch_data_of(script);

		if (![name isKindOfClass:[NSString class]]) return hm_stitch_no(HM_SW_FNAME, "function class %s has no name string", class_getName([function class]));
		if (![air isKindOfClass:[NSData class]] || [air length] == 0) {
			return hm_stitch_no(HM_SW_NOAIR, "function %s (%s) has no bitcodeData (answers it: %s)", [name UTF8String], class_getName([function class]),
					    [function respondsToSelector:sel_getUid("bitcodeData")] ? "yes, empty" : "no");
		}
		if (script != nil && values == nil) {
			return hm_stitch_no(HM_SW_NOAIR, "function %s: specializationAirScript is a %s, not bytes", [name UTF8String], class_getName([script class]));
		}
		stitch_key_str(key, [name UTF8String]);
		stitch_key_u64(key, hm_stitch_msg_uint(function, "functionType"));
		stitch_key_bytes(key, [air bytes], [air length]);
		stitch_key_u64(key, values != nil);
		if (values != nil) stitch_key_bytes(key, [values bytes], [values length]);
	}
	stitch_key_u64(key, [graphs count]);
	for (id graph in graphs) {
		NSString *name = hm_stitch_msg(graph, "functionName");
		NSArray *nodes = hm_stitch_msg(graph, "nodes"), *attributes = hm_stitch_msg(graph, "attributes");

		if (![name isKindOfClass:[NSString class]]) return hm_stitch_no(HM_SW_GNAME, "graph class %s has no functionName string", class_getName([graph class]));
		stitch_key_str(key, [name UTF8String]);
		stitch_key_u64(key, [nodes count]);
		for (id node in nodes) {
			if (!hm_stitch_node_key(key, node, 0, &budget)) return NO;
		}
		/* a graph whose function writes through a buffer has no output node (nil): that, said, is part of the key */
		id output = hm_stitch_msg(graph, "outputNode");
		if (output == nil) stitch_key_str(key, "no output node");
		else if (!hm_stitch_node_key(key, output, 0, &budget)) return NO;
		stitch_key_u64(key, [attributes count]);
		for (id attribute in attributes) {
			const char *cls = class_getName([attribute class]);

			if (strncmp(cls, "MTLFunctionStitchingAttribute", 29) != 0) return hm_stitch_no(HM_SW_ATTR, "attribute class %s", cls);
			stitch_key_str(key, cls);
		}
	}
	return !key->failed || hm_stitch_no(HM_SW_KEY, "key over %u bytes", (unsigned)STITCH_CACHE_MAX_KEY);
}

/* the bytes of a data object of either kind (NSData, dispatch_data), or nil */
static NSData *
hm_stitch_data_of(id object)
{
	if ([object isKindOfClass:[NSData class]]) return object;
	if (object != nil && strncmp(class_getName([object class]), "OS_dispatch_data", 16) == 0) {
		const void *bytes = NULL;
		size_t size = 0;
		dispatch_data_t map = dispatch_data_create_map((dispatch_data_t)object, &bytes, &size);
		NSData *copy = size != 0 ? [NSData dataWithBytes:bytes length:size] : nil;

		dispatch_release(map);
		return copy;
	}
	return nil;
}

/* The metallib bytes behind LIBRARY, if it has any to give: -libraryData (the bytes, or an object that has them as -data),
 * or -serializeToURL:error: into a temporary file of the cache. HOW says which. nil when neither answers, which is said
 * once per process with the library's candidate methods (the base class is Metal's own and not documented). */
static NSData *
hm_stitch_bytes_of(id library, const char *dir, const char **how)
{
	NSData *bytes = nil;
	SEL data = sel_getUid("libraryData"), serialize = sel_getUid("serializeToURL:error:");

	if (hm_stitch_returns(library, data, '@')) {
		id raw = ((id (*)(id, SEL))objc_msgSend)(library, data);

		bytes = hm_stitch_data_of(raw);
		if (bytes == nil && raw != nil) bytes = hm_stitch_data_of(hm_stitch_msg(raw, "data"));
		if (bytes != nil) {
			*how = "libraryData";
			return bytes;
		}
	}
	if (hm_stitch_returns(library, serialize, 'B') || hm_stitch_returns(library, serialize, 'c')) {
		char path[640];
		NSError *error = nil;
		BOOL ok;

		snprintf(path, sizeof(path), "%s/serialize-%d.tmp", dir, (int)getpid());
		ok = ((BOOL (*)(id, SEL, NSURL *, NSError **))objc_msgSend)(library, serialize, [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]], &error);
		if (ok) bytes = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
		unlink(path);
		if (bytes != nil) {
			*how = "serializeToURL";
			return bytes;
		}
	}
	{
		static BOOL told;

		if (!told) {
			char list[900] = "";
			size_t used = 0;

			told = YES;
			for (Class c = object_getClass(library); c != Nil && used < sizeof(list) - 80; c = class_getSuperclass(c)) {
				unsigned count = 0;
				Method *methods = class_copyMethodList(c, &count);

				for (unsigned i = 0; i < count && used < sizeof(list) - 80; i++) {
					const char *n = sel_getName(method_getName(methods[i]));

					if (strcasestr(n, "data") != NULL || strcasestr(n, "serial") != NULL || strcasestr(n, "bytes") != NULL ||
					    strcasestr(n, "archive") != NULL) {
						used += (size_t)snprintf(list + used, sizeof(list) - used, " %s.%s", class_getName(c), n);
					}
				}
				free(methods);
			}
			hm_print("stitch cache: a stitched library (%s) gives no metallib bytes (libraryData: %s, serializeToURL: %s), so nothing is cached; candidates:%s\n",
				 class_getName(object_getClass(library)), [library respondsToSelector:data] ? "answers, but not as bytes" : "no",
				 [library respondsToSelector:serialize] ? "answers, but wrote nothing" : "no", list);
		}
	}
	*how = "none";
	return nil;
}

/* whether REBUILT is the library ORIGINAL is: the same function names, and for each the same bitcode */
static BOOL
hm_stitch_same_library(id original, id rebuilt)
{
	NSArray *names = [original functionNames];

	if (rebuilt == nil || ![[NSSet setWithArray:names] isEqualToSet:[NSSet setWithArray:[rebuilt functionNames]]]) return NO;
	for (NSString *name in names) {
		id a = [original newFunctionWithName:name], b = [rebuilt newFunctionWithName:name];
		NSData *x = hm_stitch_msg(a, "bitcodeData"), *y = hm_stitch_msg(b, "bitcodeData");
		BOOL same = x != nil && [x isEqualToData:y] && hm_stitch_msg_uint(a, "functionType") == hm_stitch_msg_uint(b, "functionType");

		[a release];
		[b release];
		if (!same) return NO;
	}
	return YES;
}

/* boot-arg metal_prewarm=N (default 0: off, today's behaviour): the window server makes N MB of GPU memory ahead, on threads of its own at
 * low priority, in the pools the first Control Center open and the first swipe home would otherwise make it in a frame (hakios-metal:
 * hakios_metal_prewarm_start). N / 2 MB goes to the texture cache, N / 4 to the buffer pools of the first two queues that present; 64 is the suggestion */
static unsigned hm_prewarm_mb;
static hakios_metal_device *hm_prewarm_gpu;   /* (the device whose thread runs: only compared, never used) */

static void
hm_prewarm_log(const char *line)
{
	hm_print("%s\n", line);
}

static unsigned hm_memlow_hold;   /* boot-arg metal_memlow_hold=N, read in init: shown on the texture cache's line */
static BOOL hm_async_free;   /* boot-arg metal_async_free=1: the fps line tells what the thread did */

static unsigned
hm_boot_arg_uint(const char *name)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (at = strstr(args, name)) == NULL) return 0;
	return (unsigned)strtoul(at + strlen(name), NULL, 0);
}

/* boot-arg metal_msaa=2|4 (default 4; 0 or 1: off): the largest multisample count the device answers YES to (-supportsSampleCount:,
 * -supportsTextureSampleCount:), and with it multisample passes are drawn in GMEM -- the bins hold the samples -- and a
 * MTLStoreActionMultisampleResolve is done by the tiles as they store (the RB's event blit averages the samples into the
 * resolveTexture, so they never reach memory) where the format allows, by the 2D engine after the pass otherwise. Off, a
 * multisample texture or pipeline is still accepted as before (SiriUICore draws into 4-sample targets without asking), is
 * drawn in sysmem, and the answer is NO. 3 and anything else but 2 and 4 read as 1. */
static unsigned
hm_msaa_max(void)
{
	static unsigned max;

	if (max == 0) {
		unsigned n = hm_boot_arg_set("metal_msaa=") ? hm_boot_arg_uint("metal_msaa=") : 4;	/* default 4; metal_msaa=0 is off */

		max = n == 2 || n == 4 ? n : 1;
		hm_print("msaa: metal_msaa=%u (%s)\n", max, max > 1 ? "supportsSampleCount answers YES up to this; multisample passes are drawn in GMEM and "
			 "resolved by their tiles where the event blit can" : "off: supportsSampleCount answers NO for more than one; multisample passes in sysmem");
	}
	return max;
}

/*
 * Whether DIR may hold this process's compiled stages: made 0700 when missing, and taken only when it is a directory
 * (not a link) of this process's user. The stages in it are machine code the GPU runs in the window server and loaded
 * without a second look at where they came from, so no one else may write there. A process shown the device compiles
 * its own stages (hm_shown(): iconservicesagent and the others of metal_procs=, as mobile), so the cache is per user:
 * one that finds the directory another user's goes on to the next. A directory of its own that an older build made open
 * to all (01777) is closed again; a stage someone else left in it is not this user's or root's, and the loader
 * (compiler.cpp: stageCacheLoad) passes over it and compiles the stage again.
 */
static bool
hm_own_cache_dir(const char *dir)
{
	struct stat st;

	mkdir(dir, 0700);
	if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
		return false;
	}
	if ((st.st_mode & 07077) != 0 && chmod(dir, 0700) != 0) {
		return false;
	}
	return access(dir, W_OK | X_OK) == 0;
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	/* (hakios) the window server is shown the device, and the processes of hm_shown(): every other client of this
	 * image's Metal (SpringBoard through SiriUICore, mediaserverd, ...) finds pipeline libraries made for Apple's GPUs
	 * with no default.metallib beside them and aborts, while without a device it takes the road it takes today.
	 * Boot-arg metal_all=1: all. */
	{
		const char *name = getprogname();

		if (!hm_shown(name)) {
			HM_ONCE("%s is not shown the device: the window server is%s%s (metal_all=1: every process; "
			    "metal_procs=NAME,NAME: those too)\n", name ? name : "?", HM_SHOWN[0] ? ", and " : "", HM_SHOWN);
			return nil;     /* (not released: before -init, _MTLDevice's -dealloc reads what -init never set) */
		}
		hmu_install();
	}
	/* (hakios) metal_m2v=1: the device is UniXNU's Metal on Vulkan instead (AdrenoMetal's frontend over metal2vulkan
	 * over Turnip, tools/mk-m2v.sh; linked in by userland/userland/build.sh M2V=1): its own objects, from the device down */
	if (native_bridge_metal_open != NULL && hm_boot_arg_set("metal_m2v=1")) {
		/* boot-arg tu_debug=FLAGS[,FLAGS]: Turnip's TU_DEBUG in the window server (sysmem, gmem, forcebin, ...) */
		{
			char args[1024] = "", value[64] = "";
			size_t size = sizeof(args) - 1;
			const char *at;

			if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "tu_debug=")) != NULL) {
				strlcpy(value, at + 9, sizeof(value));
				value[strcspn(value, " ")] = 0;
				setenv("TU_DEBUG", value, 1);
				hm_print("metal2vulkan: TU_DEBUG=%s\n", value);
			}
		}
		/* Turnip's and the runtime's own messages (stderr) into this log: the first 200 lines */
		{
			static int pipe_fds[2];

			hm_print("metal2vulkan: stderr into this log\n");    /* (hm_print_fd decided first: then kept aside from fd 2) */
			if (hm_print_fd == 2) {
				hm_print_fd = dup(2);
			}
			if (pipe(pipe_fds) == 0 && dup2(pipe_fds[1], 2) >= 0) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
					FILE *in = fdopen(pipe_fds[0], "r");
					char line[400];
					int lines = 0;

					while (in != NULL && fgets(line, sizeof(line), in) != NULL) {
						/* each distinct line once (digits aside), at most 120 of them */
						static uint32_t seen[512];
						static int distinct;
						uint32_t h = 2166136261u;
						for (const char *c = line; *c; c++) {
							if (*c < '0' || *c > '9') h = (h ^ (uint8_t)*c) * 16777619u;
						}
						bool fresh = true;
						for (int i = 0; i < distinct; i++) {
							if (seen[i] == h) { fresh = false; break; }
						}
						if (fresh && distinct < 512) seen[distinct++] = h;
						if (fresh && (lines++ < 40 || ((strstr(line, "metal2vulkan:") != NULL || strstr(line, "TU: ") != NULL) && distinct < 160))) {
							hm_print("stderr: %s", line);
						}
						if (strcasestr(line, "error") || strcasestr(line, "refus") || strcasestr(line, "warn")) {
							strlcpy(hm_m2v_last_stderr, line, sizeof(hm_m2v_last_stderr));
						}
					}
				});
			}
		}
		/* boot-arg m2v_utrace=1: Turnip's GPU trace of every render pass (u_trace) into a file, printed during the run */
		if (hm_boot_arg_set("m2v_utrace=1")) {
			setenv("MESA_GPU_TRACES", "print", 1);
			setenv("MESA_GPU_TRACEFILE", "/private/var/tmp/m2v-utrace.txt", 1);
		}
		if (&native_bridge_metal_variant_hook != NULL) {
			native_bridge_metal_variant_hook = hm_m2v_variant;
		}
		mkdir("/private/var/db/m2v", 0700);
		id device = native_bridge_metal_open("/hakios/lib/libvulkan_freedreno.dylib",
		    access("/private/var/db/m2v", W_OK) == 0 ? "/private/var/db/m2v" : "/private/var/tmp/m2v", 0, hm_m2v_missing);
		if (device != nil) {
			hm_print("device: %s (metal2vulkan over Turnip, class %s)\n", [[device name] UTF8String],
				 object_getClassName(device));
			/* QuartzCore's pipeline library opened as for hakios-metal's device (this class's method, onto the
			 * metal2vulkan device's class: it calls _MTLDevice's own, both devices' base): its pipelines then
			 * carry the labels whose variants hm_m2v_variant() finds. Its cache wants the device's target, which
			 * the frontend leaves to _MTLDevice (NULL): the name without spaces, as Metal names a device's. */
			{
				Class nb = object_getClass(device);
				SEL open = @selector(newPipelineLibraryWithFilePath:error:);
				Method ours = class_getInstanceMethod([self class], open);
				static struct MTLTargetDeviceArch target;
				static char name[64];

				snprintf(name, sizeof(name), "%s", [[[device name] stringByReplacingOccurrencesOfString:@" " withString:@""] UTF8String]);
				target.name = name;
				if (ours != NULL) {
					class_replaceMethod(nb, open, method_getImplementation(ours), method_getTypeEncoding(ours));
				}
				class_replaceMethod(nb, @selector(targetDeviceInfo),
				    imp_implementationWithBlock(^const struct MTLTargetDeviceArch *(id me) { (void)me; return &target; }), "^v16@0:8");
			}
			/* what it did, every 5 s: commits, passes, draws, refusals; the textures and the surfaces imported */
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				for (;;) {
					char status[600] = "", formats[300] = "";
					sleep(5);
					native_bridge_metal_status(status, sizeof(status));
					native_bridge_metal_formats(formats, sizeof(formats));
					hm_print("metal2vulkan: %s | %s\n", status, formats);
					if (hm_m2v_last_stderr[0] != 0) {
						hm_print("metal2vulkan: last stderr: %s", hm_m2v_last_stderr);
					}
					/* the GPU trace (m2v_utrace=1): each kind of event since the last status, counted, at the 16th to the
					 * 34th status (the gestures), the 30 commonest */
					{
						static int tick;
						static long read_to;
						FILE *trace = fopen("/private/var/tmp/m2v-utrace.txt", "r");
						++tick;
						if (trace != NULL) {
							char line[400];
							NSCountedSet *kinds = (tick >= 16 && tick <= 34) ? [NSCountedSet set] : nil;
							fseek(trace, read_to, SEEK_SET);
							while (fgets(line, sizeof(line), trace) != NULL) {
								char *at = strstr(line, ": ");
								if (kinds == nil || at == NULL) continue;
								at += 2;
								at[strcspn(at, "\n")] = 0;
								if (strncmp(at, "end_", 4) == 0) continue;
								[kinds addObject:@(at)];
							}
							read_to = ftell(trace);
							fclose(trace);
							if ([kinds count] > 0) {
								NSArray *sorted = [[kinds allObjects] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
									return [@([kinds countForObject:b]) compare:@([kinds countForObject:a])];
								}];
								for (NSUInteger i = 0; i < [sorted count] && i < 30; i++) {
									hm_print("utrace %d: %6lu %s\n", tick, (unsigned long)[kinds countForObject:sorted[i]],
										 [[sorted[i] substringToIndex:MIN([sorted[i] length], 200)] UTF8String]);
								}
							}
						}
					}
					/* the textures the runtime keeps a shadow image of, and why (its shadow.log): the first 40 */
					{
						static long read_to;
						static int told;
						FILE *log = fopen("/private/var/db/m2v/shadow.log", "r");
						char line[600];

						if (log == NULL) log = fopen("/private/var/tmp/m2v/shadow.log", "r");
						if (log != NULL) {
							fseek(log, read_to, SEEK_SET);
							while (told < 40 && fgets(line, sizeof(line), log) != NULL) {
								hm_print("metal2vulkan: shadow: %s", line);
								told++;
							}
							read_to = ftell(log);
							fclose(log);
						}
					}
				}
			});
			return [device retain];  /* (self not released: before -init, _MTLDevice's -dealloc reads what -init never set) */
		}
		char problem[256] = "";
		native_bridge_metal_first_problem(problem, sizeof(problem));
		hm_print("no metal2vulkan device (%s): hakios-metal's instead\n", problem);
	}
	hm_library_stand_ins();
	ca_prof_start();
	/* (hakios) the window server's compiled stages kept on disk (hakios-metal: compileStage's cache), so that a
	 * CoreAnimation shader compiled once is not compiled again by the next window server; and no listings.
	 * In /var/db, not /var/tmp: var_store (var_store=1 ufs_write=1) keeps /private/var across boots but leaves tmp
	 * out by design, so a cache in /var/tmp started empty at every boot and the first minute of every boot paid the
	 * 66 to 103 compiles again. A cache in the image (HM_CACHE_SEED, read-only, put there by
	 * tools/metal-cache-seed.sh from an earlier boot's) is looked in after it and never written. */
	/* (a process that may not use HM_CACHE_DIR -- the window server's sandbox, or one of hm_shown()'s that is not root --
	 * falls back on /var/tmp as before, and past a directory there that another user holds on one of its own: a cache
	 * for this boot only is better than none, and one shared with another user is worse than none) */
	{
		char mine[64];
		const char *dir = NULL;

		char kept[80];

		/* (a user's own directory in /private/var/db/hakios-metal-caches, which init makes sticky and writable by all:
		 * kept across boots by var_store as HM_CACHE_DIR is, where /var/tmp is not) */
		snprintf(kept, sizeof(kept), "/private/var/db/hakios-metal-caches/%u", (unsigned)geteuid());
		snprintf(mine, sizeof(mine), "/var/tmp/hakios-metal-cache-%u", (unsigned)geteuid());
		if (hm_own_cache_dir(HM_CACHE_DIR)) {
			dir = HM_CACHE_DIR;
		} else if (hm_own_cache_dir(kept)) {
			dir = kept;
		} else if (hm_own_cache_dir("/var/tmp/hakios-metal-cache")) {
			dir = "/var/tmp/hakios-metal-cache";
		} else if (hm_own_cache_dir(mine)) {
			dir = mine;
		}
		if (dir != NULL) {
			struct statfs fsb;

			/* (var_store saves a memory filesystem's files only through a writable flash: with ufs_write=0 every stage compiled
			 * this boot is lost at shutdown, and the next boot compiles them again -- told once, as nothing else says so) */
			if (statfs(dir, &fsb) == 0 && strcmp(fsb.f_fstypename, "ramfs") == 0 && hm_boot_arg_set(" ufs_write=0")) {
				hm_print("shader cache: %s is in memory and var_store cannot save it (ufs_write=0): stages compiled this boot are lost at shutdown\n", dir);
			}
			setenv("HAKIOS_METAL_CACHE", dir, 0);
		}
		if (!hm_boot_arg_set("metal_pipe_warm=0")) {   /* default on since 2026-12-09: icons and titles much faster (user, run 204940) */
			const char *prog = getprogname();

			hm_pipe_warm_on = 1;
			hakios_metal_pipe_warm_start(getenv("HAKIOS_METAL_CACHE"), prog);
			hm_print("pipe warm: on (default; metal_pipe_warm=0 turns it off), kernels recorded in %s\n", dir != NULL ? dir : "no directory: memory only");
		}
	}
	{
		struct stat st;

		if (stat(HM_CACHE_SEED, &st) == 0 && S_ISDIR(st.st_mode)) {
			setenv("HAKIOS_METAL_CACHE_SEED", HM_CACHE_SEED, 0);
		}
	}
	setenv("HAKIOS_METAL_LISTING", "0", 0);
	{   /* boot-arg metal_inflight=N: at most N buffers on the GPU at once from a queue (default 0: no limit) */
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_inflight=")) != NULL) {
			setenv("HAKIOS_METAL_INFLIGHT", at + strlen("metal_inflight=") , 1);   /* (to the next space, atoi-style: strtoul stops there) */
		}
		/* boot-arg metal_recent_surfaces=N: the surface buffers kept past their last user, 1 to 64 (default 4); with it a line of the hit rate
		 * ("HakiosMetal: recent surfaces: keep N, ...") every 256 wraps. Upstream HakiOS (71710d62) went to 16. */
		if ((at = strstr(args, "metal_recent_surfaces=")) != NULL) setenv("HAKIOS_METAL_RECENT_SURFACES", at + strlen("metal_recent_surfaces="), 1);
		if (hm_boot_arg_set("metal_waiter_qos=0")) setenv("HAKIOS_METAL_WAITER_QOS", "0", 1);
		/* boot-arg metal_async_submit=1: the submit ioctl is made by a submitter thread of the core's queue (default 0: on the committing thread) */
		if (hm_boot_arg_set("metal_async_submit=1")) setenv("HAKIOS_METAL_ASYNC_SUBMIT", "1", 1);
		/* boot-arg metal_wprio=N: the completion waiter thread at fixed priority N (CoreAnimation's own threads have 54 and 55) instead of
		 * the class USER_INTERACTIVE, which a daemon gets as USER_INITIATED, 37 (default: the class) */
		if ((at = strstr(args, "metal_wprio=")) != NULL) setenv("HAKIOS_METAL_WAITER_PRIO", at + strlen("metal_wprio="), 1);
		/* boot-arg metal_handler_thread=0/1: the completion handlers run on a thread of the queue's own (at the class USER_INTERACTIVE, not
		 * metal_wprio's fixed priority) instead of on the waiter (default: on when metal_wprio is set, off otherwise) */
		if ((at = strstr(args, "metal_handler_thread=")) != NULL) setenv("HAKIOS_METAL_HANDLER_THREAD", at[strlen("metal_handler_thread=")] == '0' ? "0" : "1", 1);
		/* boot-arg metal_memlow_hold=N (default 0: as before): the texture cache's wipe when memory is short waits until the shortage has lasted N
		 * seconds (see Gpu::recycleStats for what that risks; run 224603 panicked with the caches held) */
		if ((at = strstr(args, "metal_memlow_hold=")) != NULL) {
			hm_memlow_hold = (unsigned)strtoul(at + strlen("metal_memlow_hold="), NULL, 0);
			if (hm_memlow_hold != 0) setenv("HAKIOS_METAL_MEMLOW_HOLD", at + strlen("metal_memlow_hold="), 1);   /* (to the next space, strtol-style) */
		}
		if (hm_boot_arg_set("metal_cache_read=0")) setenv("HAKIOS_METAL_CACHE_READ", "0", 1);
		/* boot-args metal_delta_memo=0 / metal_bulk_append=0 / metal_bind_scratch=0 (default 1: on): the encoder's CPU cuts of
		 * render.cpp (render::sw, read once at the first draw, so set here before any): the register delta between two groups
		 * remembered across passes (exact: the words are compared whole), whole runs of command packets copied in one append,
		 * and drawWith's binding copies kept as thread scratch. Each =0 restores the old path; the command stream is the same
		 * words either way (tests/alloc_test.cpp: alloc_each_encoder_cpu_switch_leaves_the_command_stream_unchanged) */
		if (hm_boot_arg_set("metal_delta_memo=0")) setenv("HAKIOS_METAL_DELTA_MEMO", "0", 1);
		if (hm_boot_arg_set("metal_bulk_append=0")) setenv("HAKIOS_METAL_BULK_APPEND", "0", 1);
		if (hm_boot_arg_set("metal_bind_scratch=0")) setenv("HAKIOS_METAL_BIND_SCRATCH", "0", 1);
		if (hm_spike_on()) setenv("HAKIOS_METAL_SPIKE", "1", 1);   /* (the core asks the kernel for the times from 16.6 ms, not 50) */
		/* metal_key_fast=0 (DRAW-PLAN step 1): the program key hashed and both stages compared every draw, not skipped for the last draw's Program */
		if (hm_boot_arg_set("metal_key_fast=0")) setenv("HAKIOS_METAL_KEY_FAST", "0", 1);
		/* metal_prog_sticky=0 (DRAW-PLAN step 2): every draw invalidates the stages and loads its program, immediates and UBO descriptors again,
		 * not only when its program differs from the last draw's in the same stream (tests/alloc_test.cpp: alloc_sticky_program_loads_...) */
		if (hm_boot_arg_set("metal_prog_sticky=0")) setenv("HAKIOS_METAL_PROG_STICKY", "0", 1);
		/* boot-arg metal_costfloor=0 / metal_spareuses=0 (default 1: on): the pass-cost floor, the buffer-use lists kept (command.cpp) */
		if (hm_boot_arg_set("metal_costfloor=0")) setenv("HAKIOS_METAL_COSTFLOOR", "0", 1);
		/* boot-arg metal_f32=1 (default unset: nothing changes; bisect knob for the hero clock's streaks): every 16-bit float and integer
		 * arithmetic, phi, varying, texture result and colour output of a graphics stage is compiled at 32 bits (memory, texture and render target
		 * formats unchanged), so a half-precision ir3 codegen bug cannot be the cause. metal_f32=2: only stages whose function name starts with
		 * path_, filter_, accumulator_ or primitive_image. metal_f32=4: the same list and uber_ (RenderBox's uber shaders, which draw the
		 * glyph chain's output into the layer). Only in SpringBoard, or the processes of metal_f32_procs=NAME,NAME. Part of the stage
		 * cache's key (compiler.cpp), so cached 16-bit stages are never used. */
		{
			const int f32 = hm_boot_arg_set("metal_f32=1") ? 1 : hm_boot_arg_set("metal_f32=2") ? 2 : hm_boot_arg_set("metal_f32=4") ? 4 : 0;

			if (f32 != 0) {
				const char *prog = getprogname();
				const char *list = strstr(args, "metal_f32_procs=");
				int mine = list == NULL && strcmp(prog, "SpringBoard") == 0;

				if (list != NULL) {
					size_t n = strlen(prog);

					for (list += strlen("metal_f32_procs="); *list != 0 && *list != ' '; ) {
						if (strncmp(list, prog, n) == 0 && (list[n] == ',' || list[n] == ' ' || list[n] == 0)) mine = 1;
						while (*list != 0 && *list != ' ' && *list != ',') list++;
						if (*list == ',') list++;
					}
				}
				if (mine) {
					setenv("HAKIOS_METAL_F32", f32 == 1 ? "1" : f32 == 2 ? "2" : "4", 1);
					hm_print("metal_f32=%d: 16-bit arithmetic compiled at 32 bits in %s\n", f32, prog);
				}
			}
		}
		/* boot-arg metal_reorder_loads=0 (default 1: on): read-only SSBO loads marked reorderable (compiler.cpp) */
		if (hm_boot_arg_set("metal_reorder_loads=0")) setenv("HAKIOS_METAL_REORDER_LOADS", "0", 1);
		/* boot-arg metal_ib_zero=0 (default 1: on): an explicit imageblock is zeroed at kernel entry (W * H + 1 elements, then a barrier), so
		 * unwritten elements read as zero; 0: left as the memory had it, one pass cheaper (compiler.cpp, air_intrinsics.c) */
		if (hm_boot_arg_set("metal_ib_zero=0")) setenv("HAKIOS_METAL_IB_ZERO", "0", 1);
		/* boot-arg metal_ib_parallel=0 (default 1: on): the imageblock slice write that the AIR guards by thread (0,0) is spread over the group, and the
		 * entry zero pass is skipped when every element is overwritten before the barrier; 0: the serial loop of thread (0,0), the pass always. The zero pass is emitted once, at the entry point only, in either setting: a helper function no longer repeats it, and 0 does not bring those per-callee passes back (compiler.cpp, air_intrinsics.c) */
		if (hm_boot_arg_set("metal_ib_parallel=0")) setenv("HAKIOS_METAL_IB_PARALLEL", "0", 1);
		if (hm_boot_arg_set("metal_spareuses=0")) setenv("HAKIOS_METAL_SPAREUSES", "0", 1);
		/* boot-arg metal_deadmrt=0 / metal_conddraws=0 (default 1: on): no GMEM bin for an attachment written for nothing, and a tile no primitive reaches
		 * skipping its draws and fetch invalidation (render.cpp; the latter needs metal_gmem_skip_empty on, as the conditional loads and stores do) */
		if (hm_boot_arg_set("metal_deadmrt=0")) setenv("HAKIOS_METAL_DEADMRT", "0", 1);
		if (hm_boot_arg_set("metal_conddraws=0")) setenv("HAKIOS_METAL_CONDDRAWS", "0", 1);
		/* boot-arg metal_split_draws=N: a program but the window server gives the GPU its buffers in slices of about N draws (default 0: whole) */
		if ((at = strstr(args, "metal_split_draws=")) != NULL && !hm_window_server()) setenv("HAKIOS_METAL_SPLIT_DRAWS", at + strlen("metal_split_draws="), 1);
	}
	if (hm_boot_arg_set("metal_tex_pool=0")) setenv("HAKIOS_METAL_TEXPOOL_MB", "0", 1);
	if (hm_boot_arg_set("metal_tex_big=0")) setenv("HAKIOS_METAL_TEXPOOL_BIG_SECONDS", "0", 1);
	/* (on unless boot-arg metal_pool_prefill=0. It was off for one run, after a panic in vm_purgeable_object_remove that the pool
	 * was suspected of; the modem's RMTFS buffer DMAing into kernel RAM (09576816) explains it. Heavy windows of the run before
	 * made 100 to 335 buffers each -- 20 to 100 MB of fresh write-combined memory in draw calls -- and the core's time in
	 * draws grew with it: 68 ms a window with under 5 made, 266 with 30 to 99, 422 with more than 100.) */
	setenv("HAKIOS_METAL_PREFILL", hm_boot_arg_set("metal_pool_prefill=0") ? "0" : "1", 1);
	hm_ensure_spi([self class]);
	hm_functions_encode_from_metadata();
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}
	/*
	 * No GPU, no device. hakios-metal opens the kernel's HakiosGPU client, which exists only when the kernel has
	 * started the Adreno (boot-arg gpu=1, firmware in fw/). Returning nil here makes Metal skip the service -- its
	 * MTLRegisterDevices does so silently, which is why the reason is printed first -- and every process then takes
	 * the software road it takes today. The alternative, a device that exists and refuses every buffer, was measured
	 * worse than none: it lets CoreAnimation choose the Metal road and abort on it.
	 */
	_gpu = hakios_metal_open();
	if (_gpu == NULL) {
		hm_print("no device: %s\n", hakios_metal_error());
		[self release];
		return nil;
	}
	/* Without this the device inherits _MTLDevice's own name, "Apple GPU": true of the code, false of the hardware.
	 * The chip id is asked of the kernel (hakios-metal reads it off the GPU's parameters), not written down. */
	_name = [[NSString alloc] initWithFormat:@"Adreno (hakios-metal, chip %#llx)", (unsigned long long)hakios_metal_gpu_id(_gpu)];
	{
		/* boot-arg xr10= (short: the boot line is full; default 1, xr10=0 turns it off): 554 and 550 stored in 4 bytes a pixel, see
		 * texture.cpp kXr10Rows. Half the memory traffic of CoreAnimation's wide-colour surfaces; ui_bench 2026-12-15: GPU time
		 * 18.9/19.5 s with it against 21.5 s without, fps the same. The texture still reports the pixelFormat asked:
		 * hakios_metal_texture_format is the asked format, only the storage changes. */
		char xr10_arg[16];
		unsigned xr10 = 1;

		hm_boot_arg("xr10=", xr10_arg, sizeof(xr10_arg));
		if (xr10_arg[0] != '\0') xr10 = (unsigned)strtoul(xr10_arg, NULL, 0);
		hakios_metal_set_xr10(xr10 == 1);   /* latched by the first device: a later one cannot flip the formats of textures that exist */
		if (xr10 == 1) hm_print("xr10=1: BGR10_XR as RGB10A2Unorm, RGB10A8_2P_XR10 as RGBA8Unorm (values clamp to 0..1)\n");
		else if (xr10 != 0) hm_print("xr10=%u ignored (only xr10=1 enables it)\n", xr10);
	}
	if (hm_window_server() && hm_prewarm_gpu == NULL && (hm_prewarm_mb = hm_boot_arg_uint("metal_prewarm=")) != 0) {
		char mb[16];

		snprintf(mb, sizeof(mb), "%u", hm_prewarm_mb);
		setenv("HAKIOS_METAL_PREWARM_MB", mb, 1);   /* (before any queue: each reads it as it is made) */
		hm_prewarm_gpu = _gpu;
		hakios_metal_prewarm_start(_gpu, hm_prewarm_mb, getenv("HAKIOS_METAL_CACHE"), hm_prewarm_log);
	}
	/* boot-arg metal_async_free=1 (default 0: off, today's behaviour; metal_async_free_mb=N bounds the bytes waiting, 32): the unmap and
	 * close of a buffer let go on a CoreAnimation thread is done by a low-priority thread of the device (hakios_metal_async_free_start) */
	/* boot-arg metal_bo_async (default ON; metal_bo_async=0 off; the old metal_async_free=N / metal_async_free_mb=N still set the bound, 256 MB) */
	if (hm_window_server() && !hm_boot_arg_set("metal_bo_async=0")) {
		hm_async_free = YES;
		hakios_metal_async_free_start(_gpu, hm_boot_arg_uint("metal_async_free_mb="));
	}
	/* The struct -targetDeviceInfo answers by pointer, filled once here where nobody can have asked yet: the name
	 * with its spaces removed is Apple's own rule for a device that does not answer, and the bytes are copied into
	 * the object because the pointer is handed out for as long as the device lives. */
	snprintf(_targetName, sizeof(_targetName), "%s",
		 [[_name stringByReplacingOccurrencesOfString:@" " withString:@""] UTF8String]);
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	hm_print("device: %s on IOAcceleratorES service %#x; the compiler is %s; feature profile %lu; "
		 "pipelines.%s is the precompiled pipeline library Metal will look for and not find\n",
		 [_name UTF8String], (unsigned)port,
		 hakios_metal_has_compiler() ? "in this build" : "NOT in this build (make ios MESA=1): every pipeline will be refused",
		 (unsigned long)[self featureProfile], _targetName);
	return self;
}

- (void)dealloc
{
	if (_gpu != NULL) {
		if (_gpu == hm_prewarm_gpu) hm_prewarm_gpu = NULL;
		hakios_metal_close(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[_name release];
	[_architecture release];
	[super dealloc];
}

- (hakios_metal_device *)hakiosDevice { return _gpu; }

/* The profile is what -[_MTLDevice initLimits] switches on: measured on the phone, 0, 1 and 4 to 9 fill the limits
 * table and 2, 3 and 10 to 12 abort inside Apple on _limits.maxColorAttachments > 0. 0 claims only Apple1 and Common1
 * in -supportsFamily:, and that cost SpringBoard its life: MPSDevice::GetMPSDevice asks for Apple8 down to Apple2
 * (1008 .. 1002) and, with none, MPSKernel's init reports "device is not supported" through MTLReportFailure, which
 * aborts -- from the Siri orb SpringBoard builds at startup (logs/202838-run.log, seven crashes in a row). 1 claims
 * Apple1, Apple2 and Common1 (measured: the line at the first queue), the least that MPS takes; the render test passes
 * as with 0, and SpringBoard then finishes its startup and stays up (logs/203759-run.log). What Apple2 promises beyond
 * Apple1 that is not served -- ASTC, say -- is refused where it is asked for, by name, as everything else is. */
- (NSUInteger)featureProfile
{
	/* EXPERIMENT (davinci 2026-12-14): the iOS 27 hero wallpaper's CelosiaRenderer asks the device about its families,
	 * argument buffers, sparse tiers and ray tracing, and never builds its scene on profile 1 (only CoreAnimation's
	 * own pipelines were ever linked). Profile 5 is the first that claims Apple4; asked of that one process only,
	 * since MPS and the rest are measured on 1. */
	static int mercury = -1;

	if (mercury < 0) {
		unsigned n = hm_boot_arg_uint("metal_mercury_profile=");	/* default 5; 1 turns it off */
		unsigned all = hm_boot_arg_uint("metal_profile=");		/* every process; absent: 1, Mercury's own 5 */

		mercury = all ? (int)all : strcmp(getprogname(), "MercuryPosterExtension") == 0 ? (n ? (int)n : 5) : 1;
	}
	return (NSUInteger)mercury;
}

/* Not measured: nothing has asked the kernel what one allocation may be. It only has to be non-zero for initLimits
 * to accept it; a buffer longer than the kernel gives is refused at -newBufferWithLength:options:, with the reason. */
- (uint64_t)maxBufferLength { return 256ULL << 20; }

/* profile 0's own maxVertexAmplificationCount is 1 */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }
/*
 * One sample by default, as metal_driver.m answers. A multisample pass IS drawn (sysmem, the RB writing every covered sample)
 * and resolved (the 2D engine averaging them, texture.cpp), so the answer is the policy's, not the hardware's: 2 and 4 only
 * with boot-arg metal_msaa=2|4, which also puts those passes in GMEM and their resolves in the tiles (hm_msaa_max). Unanswered,
 * the forward returned zeros -- no for every count, 1 included -- and MercuryPosterExtension (the iOS 27 hero wallpaper) drew
 * nothing (davinci 2026-12-14). -supportsTextureSampleCount: is _MTLDevice's tail call into this one.
 */
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1 || ((count == 2 || count == 4) && count <= hm_msaa_max()); }

/* Tile shaders are Apple4's (an imageblock read in a fragment function, a kernel run over the tile): the families a
 * higher profile claims make Apple's own -supportsTileShaders answer YES, CoreAnimation then builds its four tile-shader
 * pipelines at start-up, the compiler here refuses a stage-in or fragment imageblock (air_to_nir.c, "interface: an
 * imageblock input"; only a compute kernel's explicit imageblock is served) and backboardd aborts with "Metal failed to build render pipeline with tile shader" (davinci 2026-12-14, metal_profile=7).
 * Until the driver breaks a pass at the tile and runs the work as a kernel, the answer is NO whatever the family says. */
HM_CAPS_PLAIN(BOOL, supportsTileShaders)

/* No render target here is rotated: the RB writes rows as they lie, and a turned framebuffer is drawn upright and laid
 * in by the 2D engine (-newTextureWithDescriptor:iosurface:plane:). backboardd does not ask this before it makes one --
 * it set rotation 3 over the display surface with NO answered here as well -- so the answer is the truth for whoever
 * does ask, not what keeps backboardd going. */
- (BOOL)supportsRenderTargetTextureRotation { return NO; }

/* where a texture over a buffer's bytes may start, and its rows' pitch: what the texture processor takes from memory as
 * it lies (-[HakiosMetalBuffer newTextureWithDescriptor:offset:bytesPerRow:]). IconRendering lays its textures out by
 * these; the zeros a missing method returned told it any offset would do. */
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }

/* The answer that cannot be nil: see the header. A zeroed struct with an empty name is what Metal's own second cache
 * (the one for `functions`) builds for itself, which is the measurement that says this shape is acceptable; the pipeline
 * cache file then fails to open, Metal fills an NSError "Could not open pipeline cache file" and QuartzCore carries on. */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	if (_target.name == NULL) {
		_target.name = _targetName;   /* an object built with plain -init: the array is zeroed, so it spells "" */
	}
	HM_ONCE("targetDeviceInfo was asked for (pipelines.%s); answered with a real struct because _MTLDevice's own "
		"answer is a NULL its caller dereferences\n", _target.name);
	return &_target;
}

/*
 * iOS 26 and 27 ask this where 16.5 asked -targetDeviceInfo: +[MTLLoader sliceIDForDevice:legacyDriverVersion:
 * airntDriverVersion:] sends -targetDeviceArchitecture and asserts "Target device architecture is nil" on a nil -- the
 * first thing backboardd's CoreAnimation did with a device of ours on iOS 26, 117 ms into its life (measured with the
 * first generation's plug-in, components/metal/src/metal_driver.m, whose answer this is). The answer is Metal's own
 * MTLTargetDeviceArchitecture, of which the loader reads the cpu type and subtype (the slice of a binary archive to
 * take) and the driver version: a cpu type of 0 is no Apple GPU's, so every precompiled slice misses and each pipeline
 * is compiled from its AIR, which is what this driver does anyway.
 */
- (id)targetDeviceArchitecture
{
	if (_architecture == nil) {
		Class arch = NSClassFromString(@"MTLTargetDeviceArchitecture");
		id a = arch != Nil ? [[arch alloc] init] : nil;

		if ([a respondsToSelector:sel_getUid("setCpuType:")]) {
			((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setCpuType:"), 0);
		}
		if ([a respondsToSelector:sel_getUid("setSubType:")]) {
			((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setSubType:"), 0);
		}
		if ([a respondsToSelector:sel_getUid("setDriverVersion:")]) {
			((void (*)(id, SEL, uint64_t))objc_msgSend)(a, sel_getUid("setDriverVersion:"), 0);
		}
		_architecture = a;
		hm_print("targetDeviceArchitecture answers %s (cpu type 0: no precompiled slice is this device's)\n",
			 a != nil ? "a MTLTargetDeviceArchitecture" : "NIL: Metal has no such class here");
	}
	return _architecture;
}

/* MPSCore's GetMPSDevice takes its Apple6 branch only for the name "Apple A13 GPU" (hm_caps.h): told to MPSCore alone, and
 * only while it sees 1006 YES and 1007 NO; everyone else, and _name, _targetName and the pipelines name, stay Adreno */
- (NSString *)name
{
	NSString *own = _name != nil ? _name : @"Adreno (hakios-metal; no GPU)";
	static BOOL b6, b7, need;
	static dispatch_once_t once;

	/* (latched at the first -name: MTLAddDevice fills the families -- initLimits, then initFeatureQueries'
	 * initGPUFamilySupport -- right after -initWithAcceleratorPort:, and nothing on that way asks the name) */
	dispatch_once(&once, ^{
		b6 = [super supportsFamily:(MTLGPUFamily)1006];
		b7 = [super supportsFamily:(MTLGPUFamily)1007];
		(void)hm_caps_active();
		need = hm_caps_name_needs_image(&hm_caps_deny_list, b6, b7);
	});
	if (!need) return own;   /* profiles below Apple6 (1, Mercury's 5) and Apple7 ones: no dladdr */
	char image[64];
	hm_caps_image(__builtin_return_address(0), image, sizeof(image));
	const char *n = hm_caps_device_name_for(image, hm_caps_family_for(&hm_caps_deny_list, image, 1006, b6),
						hm_caps_family_for(&hm_caps_deny_list, image, 1007, b7));
	if (n == NULL) return own;
	HM_ONCE("name: \"%s\" told to MPSCore (GetMPSDevice keys its Apple6 variant on that exact name, NULL otherwise); "
		"everyone else gets %s\n", n, [own UTF8String]);
	return @HM_CAPS_MPS_APPLE6_NAME;   /* (the only name hm_caps_device_name_for gives: a constant, nothing made per call) */
}

/* what, then the images and offsets of the calls that led here: for finding whose object a refusal or a free is */
static void
hm_print_callers(const char *what)
{
	void *frames[12];
	int n = backtrace(frames, 12);
	char line[1024];
	size_t at = (size_t)snprintf(line, sizeof(line), "%s", what);

	for (int i = 2; i < n && at < sizeof(line) - 64; i++) {
		Dl_info info;
		if (dladdr(frames[i], &info) != 0 && info.dli_fname != NULL) {
			const char *base = strrchr(info.dli_fname, '/');
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %s+%#lx", base != NULL ? base + 1 : info.dli_fname,
					       (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_fbase));
		}
	}
	hm_print("%s\n", line);
}

/* A pipeline library (a .pipelinelib directory: pipelines.desc naming each pipeline's functions, formats and state, and
 * one file of compiled pipelines per Apple GPU) is how ActivityRingsUI -- the Fitness widget's rings -- and QuartzCore
 * build their pipelines: -newRenderPipelineStateWithName:... turns pipelines.desc into an ordinary descriptor and hands
 * it to -newRenderPipelineStateWithDescriptor:options:reflection:error:, which this plug-in serves from the functions.
 * Metal's loader will not get that far without a compiled-pipeline file for this GPU, which no library has: it fails
 * with "Could not open pipeline cache file: <path>", the widget gets nil and draws with no pipeline.
 *
 * So the library is opened again from a copy of its directory in this process's temporary directory: pipelines.desc,
 * functions and the .metallib files beside it as symbolic links, and as the missing file an empty cache that Metal's own
 * _MTLPipelineCache writes (readOnly:NO, then -write), so no byte of its format is spelled here. An empty cache answers
 * every lookup with a miss, which is the truth: nothing is precompiled for this GPU. */
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	NSError *first = nil;
	id library = [super newPipelineLibraryWithFilePath:path error:&first];
	NSString *message, *missing, *mirror, *parent;
	NSFileManager *fm = [NSFileManager defaultManager];
	NSRange at;
	Class cacheClass = NSClassFromString(@"_MTLPipelineCache");
	id cache;

	if (library != nil || path == nil) {
		if (error != NULL) *error = first;
		return library;
	}
	message = [first localizedDescription];
	at = message != nil ? [message rangeOfString:@"Could not open pipeline cache file: "] : NSMakeRange(NSNotFound, 0);
	if (at.location == NSNotFound || cacheClass == Nil) {
		/* no pipelines.desc is a directory that is no pipeline library (mediaserverd asks of a .bundle holding a
		 * default.metallib alone): Metal's own answer, as an Apple GPU would get, and nothing this device lacks */
		const BOOL notALibrary = message != nil && [message rangeOfString:@"pipelines.desc"].location != NSNotFound;
		hm_print("%s a pipeline library at %s: %s\n", notALibrary ? "no" : "refused:", [path fileSystemRepresentation],
			 message != nil ? [message UTF8String] : "no reason given");
		if (error != NULL) *error = first;
		return nil;
	}
	missing = [[message substringFromIndex:NSMaxRange(at)] lastPathComponent];
	parent = [path stringByDeletingLastPathComponent];
	mirror = [[NSTemporaryDirectory() stringByAppendingPathComponent:@"hakios-pipelinelib"]
		  stringByAppendingPathComponent:[NSString stringWithFormat:@"%lx", (unsigned long)[path hash]]];
	NSString *frame = [mirror stringByAppendingPathComponent:[parent lastPathComponent]];
	NSString *copy = [frame stringByAppendingPathComponent:[path lastPathComponent]];
	[fm createDirectoryAtPath:copy withIntermediateDirectories:YES attributes:nil error:NULL];
	/* the library's own files, and the libraries its descriptions name, which are found beside it */
	for (NSString *entry in [fm contentsOfDirectoryAtPath:path error:NULL]) {
		if ([entry isEqualToString:@"pipelines.desc"] || [entry isEqualToString:@"functions"]) {
			[fm createSymbolicLinkAtPath:[copy stringByAppendingPathComponent:entry]
				 withDestinationPath:[path stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	for (NSString *entry in [fm contentsOfDirectoryAtPath:parent error:NULL]) {
		if ([[entry pathExtension] isEqualToString:@"metallib"]) {
			[fm createSymbolicLinkAtPath:[frame stringByAppendingPathComponent:entry]
				 withDestinationPath:[parent stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	/* QuartzCore's of this image (the iPhone X's) has no default.metallib beside it; the one made of its own functions
	 * file (hakios: merge_metallib.py, the four uber shaders, one variant each -- hm_bitcode_for() picks the variant a
	 * pipeline needs) stands in for it, from where the image puts it */
	NSString *ours = @"/hakios/share/ca-share/QuartzCore-default.metallib";
	NSString *beside = [frame stringByAppendingPathComponent:@"default.metallib"];
	if ([path rangeOfString:@"QuartzCore.framework"].location != NSNotFound && ![fm fileExistsAtPath:beside] &&
	    [fm fileExistsAtPath:ours]) {
		[fm createSymbolicLinkAtPath:beside withDestinationPath:ours error:NULL];
		hm_print("QuartzCore's pipeline library is given %s as its default.metallib\n", [ours fileSystemRepresentation]);
	}
	NSString *cachePath = [copy stringByAppendingPathComponent:missing];
	if (![fm fileExistsAtPath:cachePath]) {
		cache = ((id (*)(id, SEL, NSString *, BOOL, const struct MTLTargetDeviceArch *))objc_msgSend)(
			[cacheClass alloc], sel_registerName("initWithFilePath:readOnly:deviceInfo:"), cachePath, NO, [self targetDeviceInfo]);
		if (cache != nil && [cache respondsToSelector:sel_registerName("write")]) {
			((void (*)(id, SEL))objc_msgSend)(cache, sel_registerName("write"));
		}
		[cache release];
	}
	NSError *second = nil;
	library = [super newPipelineLibraryWithFilePath:copy error:&second];
	hm_print("a pipeline library at %s had no %s; opened through %s with an empty cache Metal wrote: %s\n",
		 [path fileSystemRepresentation], [missing UTF8String], [copy fileSystemRepresentation],
		 library != nil ? "it opened" : (second != nil ? [[second localizedDescription] UTF8String] : "nil, no reason given"));
	if (error != NULL) *error = library != nil ? nil : (second != nil ? second : first);
	return library;
}

- (uint64_t)registryID
{
	uint64_t entry = 0;

	if (_acceleratorService != IO_OBJECT_NULL && IORegistryEntryGetRegistryEntryID(_acceleratorService, &entry) == KERN_SUCCESS) {
		return entry;
	}
	return 0;
}

/* true of this SoC: the GPU reads the same DRAM the processor does, and every buffer here is mapped on both sides */
- (BOOL)hasUnifiedMemory { return YES; }

/* CoreImage sizes its caches by these two (asked in iconservicesagent at its first context): all of the phone's memory
 * is shared with the GPU and none of it is the GPU's alone, as hasUnifiedMemory says. The zeros a missing method gave
 * told it the GPU had no memory at all. */
- (uint64_t)sharedMemorySize
{
	uint64_t bytes = 0;
	size_t size = sizeof(bytes);

	return sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 ? bytes : 0;
}
- (uint64_t)dedicatedMemorySize { return 0; }

/* the GPU memory this device has allocated and not given back (hakios-metal counts every buffer it asks the kernel
 * for); Resident Evil 4 sizes what it keeps resident by it */
- (NSUInteger)currentAllocatedSize
{
	return _gpu != NULL ? (NSUInteger)hakios_metal_device_allocated_bytes(_gpu) : 0;
}

/* 1024 is the A6xx threadgroup limit and the NDRANGE fields' width (hakios-metal's compute::kMaxLocalThreads); each
 * dimension alone may be that large, the product may not, and the dispatch refuses one that is, by name */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }

/* --- capability queries: the families and the sets go to Apple's answers, the plain ones as HM_CAPS_PLAIN says
 * (metal_caps_log=, metal_caps_deny=, metal_caps_set=: see hm_caps_active) --- */

- (BOOL)supportsFamily:(MTLGPUFamily)family
{
	BOOL answer = [super supportsFamily:family];

	if (!hm_caps_active()) return answer;
	/* (the default deny is always on: skip the image lookup for a family nothing denies, unless logging) */
	if (!hm_caps_log_on && (!answer || !hm_caps_family_listed(&hm_caps_deny_list, (unsigned long)family))) return answer;
	return (BOOL)hm_caps_answer(__builtin_return_address(0), "supportsFamily:", (long)family, 1, 1, (long)answer);
}

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
	BOOL answer = [super supportsFeatureSet:featureSet];

	(void)hm_caps_active();
	/* (never denied: the image lookup only for the log) */
	if (!hm_caps_log_on) return answer;
	return (BOOL)hm_caps_answer(__builtin_return_address(0), "supportsFeatureSet:", (long)featureSet, 1, 0, (long)answer);
}

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount
{
	BOOL answer = [super supportsTextureSampleCount:sampleCount];

	(void)hm_caps_active();
	/* (never denied: the image lookup only for the log) */
	if (!hm_caps_log_on) return answer;
	return (BOOL)hm_caps_answer(__builtin_return_address(0), "supportsTextureSampleCount:", (long)sampleCount, 1, 0, (long)answer);
}

HM_CAPS_PLAIN(MTLReadWriteTextureTier, readWriteTextureSupport)
HM_CAPS_PLAIN(MTLArgumentBuffersTier, argumentBuffersSupport)
HM_CAPS_PLAIN(BOOL, supportsRaytracing)
HM_CAPS_PLAIN(BOOL, supportsRaytracingFromRender)
HM_CAPS_PLAIN(BOOL, supportsFunctionPointers)
HM_CAPS_PLAIN(BOOL, supportsFunctionPointersFromRender)
HM_CAPS_PLAIN(BOOL, supportsDynamicLibraries)
HM_CAPS_PLAIN(BOOL, supports32BitFloatFiltering)
HM_CAPS_PLAIN(BOOL, supportsBCTextureCompression)
HM_CAPS_PLAIN(BOOL, supportsPullModelInterpolation)
HM_CAPS_PLAIN(BOOL, supportsShaderBarycentricCoordinates)
HM_CAPS_PLAIN(BOOL, supportsRasterOrderGroups)
HM_CAPS_PLAIN(BOOL, areRasterOrderGroupsSupported)
HM_CAPS_PLAIN(BOOL, supportsMemorylessRenderTargets)
HM_CAPS_PLAIN(BOOL, supportsLossyCompression)
HM_CAPS_PLAIN(BOOL, supportsExtendedXR10Formats)
HM_CAPS_PLAIN(NSUInteger, iosurfaceReadOnlyTextureAlignmentBytes)
/* supportsCorrectTextureUsageBits: no class implements it, so it is added at +load only when metal_caps_set names it */

/* --- command queues --- */

/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a descriptor and end here. The
 * base class validates the descriptor and refuses nil, so a direct call with nil gets one made for it. The descriptor
 * class is private in iOS 16.5 (the SDK only forward-declares it), so it is taken from the runtime by name. */
- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	{
		/* what the profile makes the base class claim, once: the families an MPS or a CoreAnimation decides by (asked at the
		 * first queue, not in init: the base class answers from limits MTLAddDevice has not filled yet there -- a NULL read) */
		static const NSInteger families[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 2001, 2002, 3001, 3002, 3003, 5001 };
		char yes[160] = "";

		for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
			if ([(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)families[i]]) {
				char one[8];

				snprintf(one, sizeof(one), " %ld", (long)families[i]);
				strlcat(yes, one, sizeof(yes));
			}
		}
		{
			char values[900];

			(void)hm_caps_active();
			hm_caps_values_line(&hm_caps_value, values, sizeof(values));
			HM_ONCE("caps set: %s\n", values);
		}
		HM_ONCE("feature profile %lu: supportsFamily answers YES for%s; maxColorAttachments-limited features follow it\n",
			(unsigned long)[self featureProfile], yes[0] ? yes : " none");
	}
	id use = descriptor;

	if (use == nil) {
		Class cls = objc_getClass("MTLCommandQueueDescriptor");

		use = cls != Nil ? [[[cls alloc] init] autorelease] : nil;
		if (use == nil) {
			hm_print("refused: a command queue: no MTLCommandQueueDescriptor class in this Metal to build one from\n");
			return nil;
		}
	}
	return [[HakiosMetalCommandQueue alloc] initWithHakiosDevice:self descriptor:use];
}

- (id)newCommandQueue { return [self newCommandQueueWithDescriptor:nil]; }

- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
	Class cls = objc_getClass("MTLCommandQueueDescriptor");
	id descriptor = cls != Nil ? [[[cls alloc] init] autorelease] : nil;

	if (descriptor != nil && [descriptor respondsToSelector:@selector(setMaxCommandBufferCount:)]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(descriptor, @selector(setMaxCommandBufferCount:), count);
	}
	return [self newCommandQueueWithDescriptor:descriptor];
}

/* --- buffers --- */

/* every allocation here is one kind of memory -- shared, write-combined -- and the buffer says so; the options are
 * read for what cannot be given, so that a request for private storage is not silently given something else */
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	if ((options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) {
		HM_ONCE("a buffer was asked for with private storage; every buffer here is shared memory, and that is what "
			"is given (the GPU reads the same pages the processor maps)\n");
	}
	return [[HakiosMetalBuffer alloc] initWithHakiosDevice:self length:length];
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/* The GPU's memory is the kernel's allocation and nothing else: an application's own pages cannot be handed to it as
 * they are. So the bytes are copied into GPU memory as the buffer is made, and the deallocator is kept and called when
 * the buffer goes, as Metal promises. What the copy loses is the sharing: a write by the GPU is not seen in the caller's
 * pages, nor a later write by the caller in the GPU's. QuartzCore's one caller (CA::OGL::MetalContext::
 * copy_image_to_texture) wraps a decoded image to blit it into a texture at once, which loses neither; refusing it had
 * left those textures as whatever memory they were given. */
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	HakiosMetalBuffer *buffer = [self newBufferWithBytes:bytes length:length options:options];

	HM_ONCE("a no-copy buffer was asked for; its bytes are copied into GPU memory, so neither side sees the other's later "
		"writes\n");
	if (buffer != nil && deallocator != nil) {
		[buffer hakiosSetDeallocator:deallocator bytes:bytes length:length];
	}
	return buffer;
}

/* the layout of a texture's bytes as -newTextureWithBytesNoCopy: here reads them (HakiosMetalTextureLayout says what) */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed
{
	unsigned bw, bh, bytes;

	(void)backed;
	if (descriptor == nil || !hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) ||
	    ([descriptor textureType] != MTLTextureType2D && [descriptor textureType] != MTLTextureType1D) || [descriptor arrayLength] != 1 ||
	    [descriptor depth] != 1) {
		hm_print("refused: a texture layout for pixel format %lu, type %lu: a 1D or 2D texture of a format this device serves\n",
			 (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor textureType]);
		return nil;
	}
	return [[HakiosMetalTextureLayout alloc] initWithDescriptor:descriptor blockW:bw blockH:bh bytes:bytes];
}

/* A texture over the caller's bytes (QuartzCore's, for an image it already holds in memory): copied into a texture of
 * the GPU's own, as a no-copy buffer is, with the rows LENGTH / height bytes apart -- the one layout the call can mean
 * without a bytesPerRow of its own. The caller's bytes are handed back to its deallocator when the texture goes. */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)descriptor
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	HakiosMetalTexture *texture = [self newTextureWithDescriptor:descriptor];
	NSUInteger height = [descriptor height], width = [descriptor width];
	NSUInteger pitch = height != 0 ? length / height : 0;
	unsigned bw = 1, bh = 1, bytesPer = 0;

	if (texture == nil) {
		return nil;   /* refused by name in -newTextureWithDescriptor: */
	}
	/* a compressed format, or levels: the bytes are in the layout -newTextureLayoutWithDescriptor: described (each level
	 * in turn, rows of blocks packed tight), as ImageIO staged them through it */
	if (hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytesPer) && (bw > 1 || bh > 1 || [descriptor mipmapLevelCount] > 1)) {
		const NSUInteger levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
		NSUInteger offset, row, rows;

		hm_tight_level(width, height, levels, bw, bh, bytesPer, levels, &offset, &row, &rows);
		if (bytes == NULL || length < offset) {
			hm_print("refused: a no-copy %s texture of %lux%lu, %lu levels over %lu bytes: its layout takes %lu\n", bw > 1 ? "compressed" : "mipmapped",
				 (unsigned long)width, (unsigned long)height, (unsigned long)levels, (unsigned long)length, (unsigned long)offset);
			[texture release];
			return nil;
		}
		for (NSUInteger l = 0; l < levels; l++) {
			hm_tight_level(width, height, levels, bw, bh, bytesPer, l, &offset, &row, &rows);
			[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, MAX(width >> l, (NSUInteger)1), MAX(height >> l, (NSUInteger)1))
						   mipmapLevel:l withBytes:(const uint8_t *)bytes + offset bytesPerRow:row];
		}
		if (deallocator != nil) {
			[texture hakiosSetDeallocator:deallocator bytes:bytes length:length];
		}
		return texture;
	}
	if (bytes == NULL || pitch < width * hakios_metal_texture_bytes_per_pixel([texture hakiosTexture])) {
		hm_print("refused: a no-copy texture of %lux%lu over %lu bytes: rows of %lu bytes do not hold the width\n",
			 (unsigned long)width, (unsigned long)height, (unsigned long)length, (unsigned long)pitch);
		[texture release];
		return nil;
	}
	HM_ONCE("a no-copy texture was asked for; its bytes are copied into GPU memory, so neither side sees the other's later writes\n");
	[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bytes bytesPerRow:pitch];
	if (deallocator != nil) {
		[texture hakiosSetDeallocator:deallocator bytes:bytes length:length];
	}
	return texture;
}

/* --- pipeline states: where hakios-metal's compiler is asked to work --- */

/* The nil this device returns, with the sentence that goes with it: an NSError for the caller and a printed line for the
 * log, because a caller that swallows the NSError (QuartzCore does) would otherwise swallow the reason with it. */
/* The values a pipeline's function was specialised with (-[MTLLibrary newFunctionWithName:constantValues:error:]), as
 * hakios-metal's compiler takes them: each constant the function declares (functionConstantsDictionary: name to
 * MTLFunctionConstant, its index and type) with the value -[_MTLFunctionInternal baseFunctionConstantValues] holds
 * for it (-constantValueWithFunctionConstant:, a pointer to the value's bytes, or NULL when none was given). The bytes
 * go into the 64-bit word as they lie, which is the component-at-i-times-width packing the C interface asks for; a
 * constant the function declares and nobody set is left out, which tells the front end it is not defined. *COUNT
 * the number written, at most MAX. Read off this Metal's own classes by selector (Metal.framework's class dump):
 * nothing of their layout is assumed. */
static unsigned
hm_data_type_bytes(MTLDataType t)
{
	switch (t) {
	case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
	case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
	case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
	case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
	case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
	case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
	case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2:
	case MTLDataTypeLong: case MTLDataTypeULong: return 8;
	case MTLDataTypeInt3: case MTLDataTypeUInt3: case MTLDataTypeFloat3: return 12;
	case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeFloat4: return 16;   /* RenderBox's 16-byte _shader_state: the second word, bits_hi */
	default: return 0;   /* wider than the two words the front end takes: left out, and the module refuses what it cannot fold */
	}
}

/* BYTES (at most 16) of a constant's value into OUT, the low eight as bits and the rest as bits_hi */
static void
hm_set_constant_bytes(hakios_metal_constant *out, const void *v, unsigned bytes)
{
	out->bits = 0;
	out->bits_hi = 0;
	memcpy(&out->bits, v, bytes < 8 ? bytes : 8);
	if (bytes > 8) memcpy(&out->bits_hi, (const uint8_t *)v + 8, bytes - 8);
}

/* A specialised function's values as Metal hands them to its compiler: -[_MTLFunctionInternal specializationAirScript],
 * a FlatBuffers buffer with the file identifier "AIRC" (MTLFunctionConstantValuesInternal's newConstantScriptForFunction:
 * makes it). Read off the bytes of CoreAnimation's own functions on the phone, not a published schema: the root's
 * third field a table whose first field is the function's name and whose third a vector of tables, one per constant,
 * each with the constant's index (u16, field 0, absent for 0), its MTLDataType (a byte, field 1) and, at the forward
 * offset in field 2, the value's bytes. fixed_frag_lph_cph's 58 entries read as plausible values throughout -- every
 * bool 0 or 1, fc_attachment_count 2 where the pass has two targets, fc_framebuffer_fetch 1 where it reads one -- and
 * that is the whole of the evidence. Every offset is checked against the size; a buffer that does not hold together
 * gives no constants, and says so. */
static unsigned hm_function_constants_declared(id function, hakios_metal_constant *out, unsigned max);
static void hm_note_constants(const void *program, NSString *constants);
static BOOL hm_tracing(void);

static unsigned
hm_script_constants(const uint8_t *b, size_t size, hakios_metal_constant *out, unsigned max)
{
#define HM_FITS(o, n) ((uint64_t)(o) + (n) <= size)
	uint32_t root, sub, vec, n, count = 0;

	if (size < 8 || memcmp(b + 4, "AIRC", 4) != 0) {
		return 0;
	}
	/* field K of the table at T: its absolute position, or 0 when absent */
	uint64_t (^field)(uint64_t, unsigned) = ^uint64_t(uint64_t t, unsigned k) {
		int32_t so;
		uint64_t vt;
		uint16_t vlen, off;

		if (!HM_FITS(t, 4)) return 0;
		memcpy(&so, b + t, 4);
		vt = t - (int64_t)so;
		if (!HM_FITS(vt, 4)) return 0;
		memcpy(&vlen, b + vt, 2);
		if (4 + 2 * k + 2 > vlen || !HM_FITS(vt + 4 + 2 * k, 2)) return 0;
		memcpy(&off, b + vt + 4 + 2 * k, 2);
		return off != 0 ? t + off : 0;
	};
	/* the forward offset stored at position P, followed */
	uint64_t (^follow)(uint64_t) = ^uint64_t(uint64_t p) {
		uint32_t o;

		if (p == 0 || !HM_FITS(p, 4)) return 0;
		memcpy(&o, b + p, 4);
		return HM_FITS(p + o, 1) ? p + o : 0;
	};
	memcpy(&root, b, 4);
	sub = (uint32_t)follow(field(root, 2));
	vec = sub != 0 ? (uint32_t)follow(field(sub, 2)) : 0;
	if (vec == 0 || !HM_FITS(vec, 4)) {
		HM_ONCE("a specialization script that does not hold together (%zu bytes): its function is compiled with no constants\n", size);
		return 0;
	}
	memcpy(&n, b + vec, 4);
	for (uint32_t e = 0; e < n && count < max && HM_FITS(vec + 4 + 4 * e, 4); e++) {
		uint64_t et = follow(vec + 4 + 4 * e), fi, ft, fv;
		uint16_t index = 0;
		unsigned bytes;

		if (et == 0) break;
		fi = field(et, 0);
		ft = field(et, 1);
		fv = follow(field(et, 2));
		if (ft == 0 || fv == 0) continue;
		if (fi != 0 && HM_FITS(fi, 2)) memcpy(&index, b + fi, 2);
		bytes = hm_data_type_bytes((MTLDataType)b[ft]);
		if (bytes == 0 || !HM_FITS(fv, bytes)) continue;
		out[count].index = index;
		hm_set_constant_bytes(&out[count], b + fv, bytes);
		count++;
	}
	return count;
#undef HM_FITS
}

static unsigned
hm_function_constants(id function, hakios_metal_constant *out, unsigned max)
{
	SEL scriptSel = sel_getUid("specializationAirScript");

	if (function != nil && [function respondsToSelector:scriptSel]) {
		dispatch_data_t script = ((dispatch_data_t(*)(id, SEL))objc_msgSend)(function, scriptSel);

		if (script != nil) {
			const void *bytes = NULL;
			size_t size = 0;
			dispatch_data_t map = dispatch_data_create_map(script, &bytes, &size);
			unsigned n = hm_script_constants(bytes, size, out, max);

			dispatch_release(map);
			HM_ONCE("function constants: %s was specialised by a script of %zu bytes giving %u values (the first such function)\n",
				[[function name] UTF8String], size, n);
			return n;
		}
	}
	return hm_function_constants_declared(function, out, max);
}

static unsigned
hm_function_constants_declared(id function, hakios_metal_constant *out, unsigned max)
{
	SEL baseSel = sel_getUid("baseFunctionConstantValues"), valueSel = sel_getUid("constantValueWithFunctionConstant:");
	NSDictionary *declared;
	id values;
	unsigned n = 0;

	if (function == nil || ![function respondsToSelector:@selector(functionConstantsDictionary)] || ![function respondsToSelector:baseSel]) {
		return 0;
	}
	declared = [function functionConstantsDictionary];
	values = ((id(*)(id, SEL))objc_msgSend)(function, baseSel);
	if ([declared count] == 0 || values == nil || ![values respondsToSelector:valueSel]) {
		return 0;
	}
	for (NSString *name in declared) {
		MTLFunctionConstant *c = [declared objectForKey:name];
		const void *v = ((const void *(*)(id, SEL, id))objc_msgSend)(values, valueSel, c);
		unsigned bytes = hm_data_type_bytes([c type]);

		if (v == NULL || bytes == 0 || n >= max) {
			continue;
		}
		out[n].index = (unsigned)[c index];
		hm_set_constant_bytes(&out[n], v, bytes);
		n++;
	}
	HM_ONCE("function constants: %s declares %lu and was given %u of them (the first function seen with constants)\n",
		[[function name] UTF8String], (unsigned long)[declared count], n);
	return n;
}

/* boot-arg metal_rbtrace=1 (a diagnostic, nothing drawn differently): RenderBox's glyph chain (the lock-screen clock's
 * digits: path_distance/path_interior into an RG32Float coverage target, accumulator_color, filter_blur, filter_distance,
 * primitive_image) draws streaked from the first frame it links, and no log says with what. Each of its pipelines says its
 * blend per attachment, sample count and depth/stencil formats, its fragment function's specialisation script in hex (the
 * 16-byte _shader_state hm_data_type_bytes leaves out) and its AIR as airdump lines (tools/airdump.py), each module once;
 * each distinct draw says its primitive, counts, cull, winding, stencil, attachments and fragment textures (hm_rbtrace_draw) */
static BOOL
hm_rbtrace_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("metal_rbtrace=1") ? 1 : 0;
	return on == 1;
}

static BOOL
hm_rbtrace_chain(const char *program)
{
	static const char *const names[] = {"path_distance_fragment", "path_interior_fragment", "plane_color_fragment", "accumulator_color_fragment",
					    "filter_distance_fragment", "filter_blur_fragment", "primitive_image_fragment"};

	for (unsigned i = 0; program != NULL && i < sizeof(names) / sizeof(names[0]); i++) {
		if (strstr(program, names[i]) != NULL) return YES;
	}
	return NO;
}

static void
hm_rbtrace_pipeline(const char *program, MTLRenderPipelineDescriptor *descriptor, id fs)
{
	static uint64_t dumped[16];
	static unsigned ndumped;
	NSMutableString *line;

	if (!hm_rbtrace_on() || !hm_rbtrace_chain(program)) return;
	line = [NSMutableString stringWithFormat:@"rbtrace: pipe %s samples %lu a2c %d depth %lu stencil %lu;", program,
		(unsigned long)[descriptor rasterSampleCount], [descriptor isAlphaToCoverageEnabled] ? 1 : 0,
		(unsigned long)[descriptor depthAttachmentPixelFormat], (unsigned long)[descriptor stencilAttachmentPixelFormat]];
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];

		if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid) continue;
		/* (ops MTLBlendOperation, factors MTLBlendFactor: rgb src, rgb dst, alpha src, alpha dst) */
		[line appendFormat:@" [c%u f%lu blend %d op %lu/%lu fac %lu,%lu,%lu,%lu mask %#lx]", i, (unsigned long)[c pixelFormat],
			[c isBlendingEnabled] ? 1 : 0, (unsigned long)[c rgbBlendOperation], (unsigned long)[c alphaBlendOperation],
			(unsigned long)[c sourceRGBBlendFactor], (unsigned long)[c destinationRGBBlendFactor], (unsigned long)[c sourceAlphaBlendFactor],
			(unsigned long)[c destinationAlphaBlendFactor], (unsigned long)[c writeMask]];
	}
	hm_print("%s\n", [line UTF8String]);
	SEL scriptSel = sel_getUid("specializationAirScript");
	if (fs != nil && [fs respondsToSelector:scriptSel]) {
		dispatch_data_t script = ((dispatch_data_t(*)(id, SEL))objc_msgSend)(fs, scriptSel);
		const void *bytes = NULL;
		size_t size = 0;
		dispatch_data_t map = script != nil ? dispatch_data_create_map(script, &bytes, &size) : nil;

		hm_print("rbtrace: script %s %zu bytes\n", [[fs name] UTF8String], size);
		for (size_t off = 0; off < size && off < 4096; off += 256) {
			char hex[2 * 256 + 1] = "";

			for (size_t i = off; i < size && i < off + 256; i++) snprintf(hex + 2 * (i - off), 3, "%02x", ((const uint8_t *)bytes)[i]);
			hm_print("rbtrace: script %s at %zu %s\n", [[fs name] UTF8String], off, hex);
		}
		if (map != nil) dispatch_release(map);
	}
	NSData *air = fs != nil && [fs respondsToSelector:sel_getUid("bitcodeData")] ? ((NSData *(*)(id, SEL))objc_msgSend)(fs, sel_getUid("bitcodeData")) : nil;
	uint64_t fnv = 0xcbf29ce484222325ull;
	const uint8_t *b = (const uint8_t *)[air bytes];

	for (NSUInteger i = 0; i < [air length]; i++) fnv = (fnv ^ b[i]) * 0x100000001b3ull;
	@synchronized ([NSMutableString class]) {
		for (unsigned i = 0; i < ndumped; i++) {
			if (dumped[i] == fnv) return;
		}
		if (air == nil || ndumped >= sizeof(dumped) / sizeof(dumped[0])) return;
		dumped[ndumped++] = fnv;
	}
	hm_print("rbtrace: air %s %016llx %lu bytes (airdump lines follow)\n", [[fs name] UTF8String], (unsigned long long)fnv, (unsigned long)[air length]);
	hm_air_dump_raw(b, [air length]);
}

static void hm_name_format(unsigned format);

- (id)hakiosRefuse:(NSError **)error what:(const char *)what why:(NSString *)why
{
	unsigned format = 0;
	const char *at = strstr([why UTF8String], "pixel format ");

	if (at != NULL && sscanf(at, "pixel format %u", &format) == 1 && format != 0)
		hm_name_format(format);
	hm_print("refused: %s: %s\n", what, [why UTF8String]);
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"HakiosMetal" code:1 userInfo:@{ NSLocalizedDescriptionKey: why }];
	}
	return nil;
}

- (id)hakiosPipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	const double began = hm_now();
	id made = [self hakiosPipelineForFunctionTimed:function descriptor:descriptor error:error];

	hm_pipe_account((hm_now() - began) * 1e3, YES);
	hm_pipe_warm_report();
	return made;
}

- (id)hakiosPipelineForFunctionTimed:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	SEL bitcode = sel_getUid("bitcodeData");
	NSData *air;
	hakios_metal_kernel *kernel;
	BOOL fromCache = NO;

	if (function == nil) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"the descriptor names no compute function"];
	}
	if (!hakios_metal_has_compiler()) {
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:@"libhakios-metal was built without the compiler (make ios MESA=1)"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:@"the function does not answer bitcodeData, so its AIR cannot be read"];
	}
	air = hm_bitcode_for(function, nil, NO);
	if (air == nil || [air length] == 0) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"the function has no bitcode"];
	}
	{
		hakios_metal_constant constants[64];
		unsigned count = hm_function_constants(function, constants, 64);

		unsigned long long h0, s0, m0, c0, l0, n0, f0, p0, h1, s1, m1, c1, l1, n1, f1, p1;

		hakios_metal_compile_stats(&h0, &s0, &m0, &c0, &l0, &n0, &f0, &p0);
		kernel = hakios_metal_kernel_compile_bitcode_constants([air bytes], [air length], constants, count);
		hakios_metal_compile_stats(&h1, &s1, &m1, &c1, &l1, &n1, &f1, &p1);
		fromCache = (m1 == m0);
		if (kernel != NULL) {
			hm_dump_function("cs", function, "metal_dump=fn", constants, count);
		}
	}
	if (kernel == NULL) {
		/* the compiler's own sentence, passed through: it names the construct it refused */
		hm_dump_refused("cs", function);
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:[NSString stringWithFormat:@"%@: %s", [function name], hakios_metal_error()]];
	}
	hm_print("%s %s: %u resources, %u threads a threadgroup at most, execution width %u, %u bytes of threadgroup memory\n",
		 fromCache ? "from the cache" : "compiled", hakios_metal_kernel_name(kernel), hakios_metal_kernel_resource_count(kernel), hakios_metal_kernel_max_threads(kernel),
		 hakios_metal_kernel_execution_width(kernel), hakios_metal_kernel_threadgroup_memory(kernel));
	return [[HakiosMetalComputePipelineState alloc] initWithHakiosDevice:self kernel:kernel descriptor:descriptor];
}

/* The base class demands a descriptor; Apple's own -newComputePipelineStateWithFunction: builds a
 * MTLComputePipelineDescriptorInternal, so that class is used when it is there and the public one otherwise. */
- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] : (id)[[MTLComputePipelineDescriptor alloc] init];
	id state;

	if (descriptor == nil) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	state = [self hakiosPipelineForFunction:function descriptor:descriptor error:error];
	[descriptor release];
	return state;
}

- (id)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			       reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;   /* reflection comes out of Metal's compiler, which this device has not got */
	}
	return [self newComputePipelineStateWithFunction:function error:error];
}

- (void)newComputePipelineStateWithFunction:(id)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			  completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithFunction:function options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				 reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self hakiosPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			    completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/* --- render pipeline states: a vertex and a fragment function linked for one colour attachment --- */

/* Metal's buffer tables have 31 entries (profile 0's maxVertexBuffers) and a vertex descriptor as many attribute and
 * layout slots; the SDK's MTLVertexDescriptor arrays are indexed up to that. */
#define HM_MAX_VERTEX_ATTRIBUTES 31

/* A vertex descriptor that fetches nothing: nil, or one whose attributes are all MTLVertexFormatInvalid and whose layouts
 * all have stride 0 (what -[MTLVertexDescriptor init] gives). Metal hands the pipeline a copy of whatever the application
 * set, so "no vertex descriptor" arrives in either shape. Anything else names a vertex fetch ([[stage_in]] attributes
 * through VFD_DECODE/VFD_FETCH); the first such attribute is named, for the log line that says a pipeline fetches. */
static NSString *
hm_vertex_descriptor_fetch(MTLVertexDescriptor *vd)
{
	if (vd == nil) {
		return nil;
	}
	for (NSUInteger i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:i];
		MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:i];

		if (a != nil && [a format] != MTLVertexFormatInvalid) {
			return [NSString stringWithFormat:@"a vertex descriptor with attribute %lu (format %lu, offset %lu, buffer %lu)",
							  (unsigned long)i, (unsigned long)[a format], (unsigned long)[a offset], (unsigned long)[a bufferIndex]];
		}
		if (l != nil && [l stride] != 0) {
			return [NSString stringWithFormat:@"a vertex descriptor with layout %lu (stride %lu)", (unsigned long)i, (unsigned long)[l stride]];
		}
	}
	return nil;
}

/* The descriptor's attributes and layouts, Metal's numbers straight through (hakios_metal.h): every slot, described or
 * not, so that a pipeline state made from a reused descriptor carries no stale attribute. NO with the core's sentence. */
static BOOL
hm_set_vertex_descriptor(hakios_metal_program *program, MTLVertexDescriptor *vd)
{
	for (unsigned i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = vd != nil ? [[vd attributes] objectAtIndexedSubscript:i] : nil;
		MTLVertexBufferLayoutDescriptor *l = vd != nil ? [[vd layouts] objectAtIndexedSubscript:i] : nil;

		if (hakios_metal_program_set_vertex_attribute(program, i, a != nil ? (unsigned)[a format] : 0, a != nil ? (unsigned)[a offset] : 0,
							      a != nil ? (unsigned)[a bufferIndex] : 0) != 0 ||
		    hakios_metal_program_set_vertex_layout(program, i, l != nil ? (unsigned)[l stride] : 0,
							   l != nil ? (unsigned)[l stepFunction] : 1, l != nil ? (unsigned)[l stepRate] : 1) != 0) {
			return NO;
		}
	}
	return YES;
}

/*
 * Why a render pipeline descriptor cannot be served, or nil. Everything the base initialiser does not read is read here,
 * by name, BEFORE any compilation and before super is given the descriptor: the step-one contract (hakios_metal.h) is one
 * colour attachment of a served format, no depth, no stencil, one sample, no dual-source blend, and a vertex
 * plus a fragment function; a descriptor asking for more gets nil with the sentence that names the first thing it asked
 * for, rather than a pipeline that silently draws without it. Each check is one a client can trip on purpose (the test
 * program's blendingEnabled line is one of them).
 */
- (NSString *)hakiosRenderPipelineWhy:(MTLRenderPipelineDescriptor *)d
{

	if (d == nil || ![d isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
		return [NSString stringWithFormat:@"the descriptor is %s, not an MTLRenderPipelineDescriptor (Metal's own init would abort on it)",
						  d != nil ? class_getName(object_getClass(d)) : "nil"];
	}
	if ([d vertexFunction] == nil) {
		return @"the descriptor names no vertex function";
	}
	if ([[d vertexFunction] functionType] != MTLFunctionTypeVertex) {
		return [NSString stringWithFormat:@"the vertex function %@ is of type %lu, not a vertex function (1)", [[d vertexFunction] name],
						  (unsigned long)[[d vertexFunction] functionType]];
	}
	/* no fragment function is a depth-only pipeline: hakios-metal draws a built-in one that writes nothing */
	if ([d fragmentFunction] != nil && [[d fragmentFunction] functionType] != MTLFunctionTypeFragment) {
		return [NSString stringWithFormat:@"the fragment function %@ is of type %lu, not a fragment function (2)", [[d fragmentFunction] name],
						  (unsigned long)[[d fragmentFunction] functionType]];
	}
	/* colour attachment 0 may be Invalid: a pipeline drawing depth alone (a shadow map's), or one whose first target is a
	 * later index -- its [[color(0)]], if the function writes one, goes nowhere, as Metal discards it */
	/* Attachments past 0 are hakios-metal's to judge at the draw: one the fragment function writes ([[color(n)]]) is
	 * drawn into, its output's class against the attachment's format; one it does not write -- QuartzCore's
	 * downsample_4_frag_lph pass names a second target and writes colour 0 alone -- is left unwritten, as Metal leaves
	 * an output the function does not write. Their blends are handed over after the compile. */
	/* blending and the write mask are hakios-metal's (hakios_metal_program_set_blend after the compile), dual-source
	 * factors included: the draw takes a stage's [[color(0), index(1)]] as the second source */
	if ([d depthAttachmentPixelFormat] != MTLPixelFormatInvalid && [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float &&
	    [d depthAttachmentPixelFormat] != MTLPixelFormatDepth16Unorm && [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8) {
		return [NSString stringWithFormat:@"a depth attachment pixel format of %lu; Depth16Unorm (250), Depth32Float (252) and Depth32Float_Stencil8 "
						  "(260) are the depth formats served", (unsigned long)[d depthAttachmentPixelFormat]];
	}
	/* the stencil is the S8 plane of a Depth32Float_Stencil8 texture, so a stencil format is that one, alone or with the
	 * same depth format beside it */
	if ([d stencilAttachmentPixelFormat] != MTLPixelFormatInvalid && [d stencilAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8) {
		return [NSString stringWithFormat:@"a stencil attachment pixel format of %lu; Depth32Float_Stencil8 (260) is the stencil "
						  "format served", (unsigned long)[d stencilAttachmentPixelFormat]];
	}
	if ([d rasterSampleCount] != 1 && [d rasterSampleCount] != 2 && [d rasterSampleCount] != 4) {
		return [NSString stringWithFormat:@"rasterSampleCount %lu; 1, 2 and 4 samples are served", (unsigned long)[d rasterSampleCount]];
	}
	/* the vertex descriptor is not judged here: it is handed to hakios-metal after the compile (hm_set_vertex_descriptor),
	 * which knows which attributes the vertex function reads and refuses an unserved one at the draw, by name */
	if ([d isAlphaToCoverageEnabled] || [d isAlphaToOneEnabled]) {
		return @"alphaToCoverage or alphaToOne is enabled; neither is served (no MSAA, no blend state)";
	}
	if (![d isRasterizationEnabled]) {
		return @"rasterizationEnabled is NO; a pipeline that rasterizes nothing has nothing to draw here (no stream-out)";
	}
	if ([d inputPrimitiveTopology] != MTLPrimitiveTopologyClassUnspecified && [d inputPrimitiveTopology] != MTLPrimitiveTopologyClassTriangle) {
		return [NSString stringWithFormat:@"input primitive topology class %lu; triangles (3, or unspecified 0) are what step one draws",
						  (unsigned long)[d inputPrimitiveTopology]];
	}
	if ([d maxVertexAmplificationCount] > 1) {
		return [NSString stringWithFormat:@"maxVertexAmplificationCount %lu; profile 0 amplifies nothing (1)", (unsigned long)[d maxVertexAmplificationCount]];
	}
	/* linked functions are compiled into the stage that calls them (hm_linked_of); binary ones are a GPU's own code */
	if ([[[d vertexLinkedFunctions] binaryFunctions] count] != 0 || [[[d fragmentLinkedFunctions] binaryFunctions] count] != 0) {
		return @"linked binary functions are not served (another GPU's code); visible functions given as AIR are";
	}
	if ([[d vertexPreloadedLibraries] count] != 0 || [[d fragmentPreloadedLibraries] count] != 0) {
		return @"preloaded dynamic libraries are not served";
	}
	if ([d supportIndirectCommandBuffers]) {
		HM_ONCE("a render pipeline was asked to support indirect command buffers; the flag is kept by Metal's base class, and the "
			"encoder refuses -executeCommandsInBuffer: by name\n");
	}
	if ([[d binaryArchives] count] != 0) {
		HM_ONCE("a render pipeline descriptor carries %lu binary archives; none is consulted, the AIR is compiled here\n",
			(unsigned long)[[d binaryArchives] count]);
	}
	return nil;
}

/* What a function a pipeline is handed is made of, once per class: its class chain with each class's ivars, and the
 * public functionConstantsDictionary. Which of them carries the values a pipeline specialised the function with
 * (-[MTLLibrary newFunctionWithName:constantValues:error:]) is not known from the SDK, and the compiler here takes
 * every constant as unsupplied until it is: this is the reading that says where they are. */
static void
hm_describe_function(id f)
{
	static Class said[8];
	Class c = f != nil ? object_getClass(f) : Nil;

	if (c == Nil) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (said[i] == c) {
			return;
		}
		if (said[i] == Nil) {
			said[i] = c;
			break;
		}
	}
	for (Class k = c; k != Nil && k != [NSObject class]; k = class_getSuperclass(k)) {
		unsigned n = 0;
		Ivar *ivars = class_copyIvarList(k, &n);
		char names[768] = "";

		for (unsigned i = 0; i < n; i++) {
			strlcat(names, i ? ", " : "", sizeof(names));
			strlcat(names, ivar_getName(ivars[i]), sizeof(names));
		}
		free(ivars);
		hm_print("a pipeline's function %s: class %s, ivars: %s\n", [[f name] UTF8String], class_getName(k), names);
	}
	if ([f respondsToSelector:@selector(functionConstantsDictionary)]) {
		NSDictionary *fc = [f functionConstantsDictionary];

		hm_print("  ... functionConstantsDictionary: %lu entries%s%s\n", (unsigned long)[fc count], [fc count] ? ", e.g. " : "",
			 [fc count] ? [[[[fc allKeys] firstObject] description] UTF8String] : "");
	}
}

/*
 * The one entry point every form below ends in. The order is: the descriptor's own rules (above), then the compiler
 * (hakios_metal_program_new_bitcode: AIR to NIR to ir3 for both stages, the link, the format against the fragment
 * output's class -- its refusals name the construct), then Metal's base initialiser with a descriptor already known to
 * pass its asserts. Nothing is asked of Metal's -compiler, which this device has not got.
 */
/* the visible functions one pipeline links at most: its stages' own and the additional binary functions of a visible function
 * table's pipeline (RenderBox's tables are 16 entries) */
#define HM_MAX_LINKED 48

/*
 * The visible functions a render pipeline links -- its stages' MTLLinkedFunctions, functions and privateFunctions --
 * as names and AIR, into OUT (at most MOST); how many. A stage calls one by name through a function it only declares
 * (RenderBox's custom effects: custom_fn, custom_blend, the stitched wrappers of IconRendering's glass), and the
 * compiler links it in (hakios_metal_program_new_bitcode_linked). Their AIR is kept alive by KEEP.
 */
static unsigned
hm_linked_of(MTLRenderPipelineDescriptor *d, NSString *label, hakios_metal_linked *out, unsigned most, NSMutableArray *keep,
	     NSArray *additional, NSMutableArray *order)
{
	unsigned n = 0;
	SEL bitcode = sel_getUid("bitcodeData");

	/* the order is the numbering of a visible function table's handles (the k-th taken is handle k + 1, hm_fnptr.inc):
	 * the vertex stage's linked functions, the fragment stage's, then the additional binary functions of
	 * -newRenderPipelineStateWithAdditionalBinaryFunctions:error:, each group in the order it was given, so that a
	 * pipeline made from another keeps that one's numbers */
	for (id lf in @[ [d vertexLinkedFunctions] ?: [NSNull null], [d fragmentLinkedFunctions] ?: [NSNull null],
			 additional ?: [NSNull null] ]) {
		if (lf == [NSNull null]) {
			continue;
		}
		NSMutableArray *all = [lf isKindOfClass:[NSArray class]] ? [NSMutableArray arrayWithArray:lf]
									 : [NSMutableArray arrayWithArray:[lf functions] ?: @[]];
		if (![lf isKindOfClass:[NSArray class]] && [lf respondsToSelector:@selector(privateFunctions)]) {
			[all addObjectsFromArray:[lf privateFunctions] ?: @[]];
		}
		for (id f in all) {
			NSData *air = [f respondsToSelector:bitcode] ? hm_bitcode_for(f, label, NO) : nil;
			const char *name = [[f name] UTF8String];

			if (n == most || air == nil || [air length] == 0 || name == NULL) {
				HM_ONCE("a linked function %s was not taken (%s)\n", name ? name : "?",
				    n == most ? "too many" : "no AIR to read");
				continue;
			}
			[keep addObject:air];
			[keep addObject:[f name]];
			[order addObject:f];
			out[n].name = name;
			out[n].bitcode = [air bytes];
			out[n].size = [air length];
			n++;
		}
	}
	return n;
}

/* the stage cache's line, every 5 s while pipelines are being built (and at the first one after a quiet spell): how many
 * pipelines, how long they took to build all told, and what the cache did -- stages read back from /var/db (a hit, a load of
 * microseconds) against stages compiled (a miss: AIR to NIR to ir3, ms each). A cache that is kept across boots shows
 * misses near 0 on the second boot. */
/* boot-arg metal_pipeline_async=0 turns the handler forms back into synchronous ones (default on) */
static BOOL
hm_async_pipelines(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = !(sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_pipeline_async=0") != NULL);
	}
	return on != 0;
}

/* frame pacing from a histogram of frame times (0.5 ms bins): the average fps (frames over the time they took), the 1% low and
 * 0.1% low (the average fps of the slowest 1% and 0.1% of the frames, at least one), and the worst frame, ms */
static void
hm_frame_pacing(const char *what, const unsigned *bins, unsigned frames, double worst)
{
	double avg, low1, low01;

	if (frames == 0) {
		return;
	}
	fs_bins_stats(bins, frames, &avg, &low1, &low01);
	hm_print("fps: ... frame pacing (%s): %u frames while something moved, %.1f fps on average, 1%% low %.1f fps, 0.1%% low %.1f fps, "
		 "worst frame %.1f ms (target 60 average, 50 for the 1%% low)\n", what, frames, avg, low1, low01, worst * 1e3);
}

/* the same figures with the idle tails left out (plugin/frame_score.h): a frame over 50 ms counts only if the next follows within
 * 34 ms, a lone one with quiet around it (the end of an animation) is an idle tail, counted apart. Printed beside the line above,
 * which stays as it is. */
static void
hm_frame_pacing_tails(const char *what, const struct fs_figure *f)
{
	double avg, low1, low01;

	if (f->frames == 0 && f->tails == 0) {
		return;
	}
	fs_stats(f, &avg, &low1, &low01);
	hm_print("fps: ... frame pacing, idle tails out (%s): %u frames while something moved, %.1f fps on average, 1%% low %.1f fps, "
		 "0.1%% low %.1f, worst %.1f ms; idle tails %u (%.0f ms)\n", what, f->frames, avg, low1, low01, f->worst * 1e3, f->tails,
		 f->tailSum * 1e3);
}

/* (hakios) boot-arg ui_bench=N: the window of the scripted run (rwtouch bench) posts "com.hakios.ui_bench.start" and
 * ".end"; the frames counted between them (the same ones as the run's pacing: while the screen moves) get a summary of their
 * own at the end. Guarded by a mutex: the notifications arrive on a queue of theirs, the frames on the commit thread. */
static pthread_mutex_t hm_bench_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int hm_bench_active;
static struct { unsigned bins[500]; unsigned frames, hitches; double worst, began; unsigned longs; double longWorst, longSum; } hm_bench;

/* ...and per step of the script (rwtouch's mark() sets the number as the state of the notification
 * "com.hakios.ui_bench.step" and posts it; the commit thread only reads hm_bench_step, nothing per frame crosses a process).
 * A "tick" is a frame 100 ms (+-1.5 ms) after the one before: the 10 Hz commit of an idle display link, which the pacing counts
 * as a frame of a screen that moves; the lines below keep them apart. Step 0 is what came before the first step's notice,
 * and the last slot takes every step from there on. */
#define HM_BENCH_STEPS 512
#define HM_BENCH_DUMP 16000   /* a 4-round run counts 7000-8300 frames; 6000 overflowed in 90 of 91 runs */
static volatile unsigned hm_bench_step;
static int hm_bench_step_token = -1;
static struct {
	unsigned frames, slow20, slow50, ticks, longs;   /* frames counted; of them 20-50 ms, 50-250 ms (ticks not among them), ticks; gaps of 250 ms or more */
	double sum, tickSum, longSum, worst;   /* seconds: of the frames counted, of the ticks among them, of the gaps of 250 ms or more; the longest frame (ticks too) */
} hm_bench_steps[HM_BENCH_STEPS];
static struct fs_figure hm_bench_fs;   /* the window's frames with the idle tails left out (frame_score.h); fed under hm_bench_lock */
static double hm_bench_fsHeld;         /* the frame held for the next one at the last feed, 0 if none: counted as an idle tail at the window's end */
static unsigned hm_bench_tickBins[500];   /* the frames of the window but the ticks, for the summary line without them */
static unsigned hm_bench_tickFrames;
static double hm_bench_tickWorst;
static struct { uint16_t us100, step; } hm_bench_dump[HM_BENCH_DUMP];   /* every frame counted, in 0.1 ms (0xffff: a gap of 250 ms or more) */
static unsigned hm_bench_dumped, hm_bench_dumpLost;

static void
hm_bench_frame(double frame, BOOL hitch)
{
	const unsigned bin = (unsigned)(frame * 2000.0) < 499 ? (unsigned)(frame * 2000.0) : 499;
	const unsigned step = hm_bench_step < HM_BENCH_STEPS ? hm_bench_step : HM_BENCH_STEPS - 1;
	const BOOL tick = frame >= 0.0985 && frame <= 0.1015;

	pthread_mutex_lock(&hm_bench_lock);
	if (hm_bench_active) {
		hm_bench.bins[bin]++;
		hm_bench.frames++;
		if (frame > hm_bench.worst) hm_bench.worst = frame;
		if (hitch) hm_bench.hitches++;
		hm_bench_steps[step].frames++;
		hm_bench_steps[step].sum += frame;
		if (frame > hm_bench_steps[step].worst) hm_bench_steps[step].worst = frame;
		if (tick) {
			hm_bench_steps[step].ticks++;
			hm_bench_steps[step].tickSum += frame;
		} else {
			hm_bench_tickBins[bin]++;
			hm_bench_tickFrames++;
			if (frame > hm_bench_tickWorst) hm_bench_tickWorst = frame;
			if (frame > 0.050) hm_bench_steps[step].slow50++;
			else if (frame > 0.020) hm_bench_steps[step].slow20++;
		}
		if (hm_bench_dumped < HM_BENCH_DUMP) {
			hm_bench_dump[hm_bench_dumped].us100 = (uint16_t)(frame * 1e4 + 0.5);
			hm_bench_dump[hm_bench_dumped++].step = (uint16_t)step;
		} else {
			hm_bench_dumpLost++;
		}
	}
	pthread_mutex_unlock(&hm_bench_lock);
}

/* a gap of a quarter of a second or more between frames inside the window: the pacing leaves it out as a pause, but the scripted workload does not
 * pause, so here it is a hitch of its own, counted apart (its worst is the run's worst) */
static void
hm_bench_long(double gap)
{
	/* (outside the window not even the lock: the window's end prints its steps under it, while this runs under hm_fps.lock) */
	if (!hm_bench_active) return;
	pthread_mutex_lock(&hm_bench_lock);
	if (hm_bench_active) {
		hm_bench.longs++;
		hm_bench.longSum += gap;
		if (gap > hm_bench.longWorst) hm_bench.longWorst = gap;
		{
			const unsigned step = hm_bench_step < HM_BENCH_STEPS ? hm_bench_step : HM_BENCH_STEPS - 1;

			hm_bench_steps[step].longs++;
			hm_bench_steps[step].longSum += gap;
			if (hm_bench_dumped < HM_BENCH_DUMP) {
				hm_bench_dump[hm_bench_dumped].us100 = 0xffff;
				hm_bench_dump[hm_bench_dumped++].step = (uint16_t)step;
			} else {
				hm_bench_dumpLost++;
			}
		}
	}
	pthread_mutex_unlock(&hm_bench_lock);
}

/* the lines for the steps and for the window without its ticks, then the frames one by one (what the pacing figures are made of) */
static void
hm_bench_steps_print(void)
{
	double avg = 0, low1 = 0, low01 = 0, tickTime = 0;
	unsigned ticks = 0, lineStep = 0;
	char line[900];
	size_t at = 0;

	for (unsigned k = 0; k < HM_BENCH_STEPS; k++) {
		const typeof(hm_bench_steps[0]) *t = &hm_bench_steps[k];

		if (t->frames == 0 && t->longs == 0) continue;
		ticks += t->ticks;
		tickTime += t->tickSum;
		hm_print("fps: ... ui_bench step %u%s: %u frames in %.0f ms while something moved, %.1f fps (%.1f fps without its %u ticks), frames of "
			 "20-50 ms %u, 50-250 ms %u, gaps of 250 ms or more %u (%.0f ms), ticks %u, longest frame %.1f ms\n", k,
			 k == HM_BENCH_STEPS - 1 ? " or later" : "", t->frames, t->sum * 1e3, t->sum > 0 ? t->frames / t->sum : 0.0,
			 t->sum > t->tickSum ? (t->frames - t->ticks) / (t->sum - t->tickSum) : 0.0, t->ticks, t->slow20, t->slow50, t->longs,
			 t->longSum * 1e3, t->ticks, t->worst * 1e3);
	}
	fs_bins_stats(hm_bench_tickBins, hm_bench_tickFrames, &avg, &low1, &low01);
	hm_print("fps: ... frame pacing (ui_bench window, ticks left out): %u frames, %.1f fps avg, 1%% low %.1f fps, 0.1%% low %.1f fps, "
		 "worst %.1f ms; left out: %u ticks (frames 100 ms +-1.5 ms after the one before), %.0f ms\n", hm_bench_tickFrames,
		 avg, low1, low01, hm_bench_tickWorst * 1e3, ticks, tickTime * 1e3);
	/* every frame in 0.1 ms, a line a step at most as long as a line may be; P: a gap of 250 ms or more */
	for (unsigned i = 0; i < hm_bench_dumped; i++) {
		if (at != 0 && (hm_bench_dump[i].step != lineStep || at > sizeof(line) - 16)) {
			hm_print("fps: ... ui_bench frames, step %u, 0.1 ms each:%s\n", lineStep, line);
			at = 0;
		}
		if (at == 0) {
			lineStep = hm_bench_dump[i].step;
			line[0] = 0;
		}
		if (hm_bench_dump[i].us100 == 0xffff) at += (size_t)snprintf(line + at, sizeof(line) - at, " P");
		else at += (size_t)snprintf(line + at, sizeof(line) - at, " %u", hm_bench_dump[i].us100);
	}
	if (at != 0) hm_print("fps: ... ui_bench frames, step %u, 0.1 ms each:%s\n", lineStep, line);
	if (hm_bench_dumpLost != 0) {
		hm_print("fps: ... ui_bench frames: %u more not listed (the list holds %u)\n", hm_bench_dumpLost, HM_BENCH_DUMP);
	}
}

static void
hm_bench_window(BOOL start)
{
	struct timespec up;

	clock_gettime(CLOCK_MONOTONIC, &up);
	pthread_mutex_lock(&hm_bench_lock);
	if (start) {
		memset(&hm_bench, 0, sizeof(hm_bench));
		memset(hm_bench_steps, 0, sizeof(hm_bench_steps));
		memset(hm_bench_tickBins, 0, sizeof(hm_bench_tickBins));
		hm_bench_tickFrames = hm_bench_dumped = hm_bench_dumpLost = 0;
		hm_bench_tickWorst = 0;
		memset(&hm_bench_fs, 0, sizeof(hm_bench_fs));
		hm_bench_fsHeld = 0;
		{
			uint64_t state = 0;

			/* (the step the script is at already: its notice may come after the window's own) */
			if (hm_bench_step_token >= 0 && notify_get_state(hm_bench_step_token, &state) == NOTIFY_STATUS_OK) hm_bench_step = (unsigned)state;
		}
		hm_bench.began = up.tv_sec + up.tv_nsec / 1e9;
		hm_bench_active = 1;
		hm_print("fps: ... ui_bench window begins at uptime %.3f s\n", hm_bench.began);
	} else if (hm_bench_active) {
		hm_bench_active = 0;
		hm_print("fps: ... ui_bench window ends at uptime %.3f s (%.1f s)\n", up.tv_sec + up.tv_nsec / 1e9,
			 up.tv_sec + up.tv_nsec / 1e9 - hm_bench.began);
		{
			struct fs_figure v = hm_bench_fs;

			if (hm_bench_fsHeld > 0) {
				v.tails++;
				v.tailSum += hm_bench_fsHeld;
			}
			hm_frame_pacing_tails("ui_bench window", &v);
		}
		if (hm_bench.frames == 0) {
			hm_print("fps: ... frame pacing (ui_bench window): no frames while something moved\n");
		} else {
			double avg, low1, low01;

			fs_bins_stats(hm_bench.bins, hm_bench.frames, &avg, &low1, &low01);
			hm_print("fps: ... frame pacing (ui_bench window): %u frames, %.1f fps avg, 1%% low %.1f fps, 0.1%% low %.1f fps, "
				 "worst %.1f ms, %u hitches (frames over 100 ms)\n", hm_bench.frames, avg, low1, low01, hm_bench.worst * 1e3,
				 hm_bench.hitches);
			hm_print("fps: ... frame pacing (ui_bench window), gaps of 250 ms or more between frames, not in the figures above: %u, %.0f ms in all, "
				 "the longest %.1f ms\n", hm_bench.longs, hm_bench.longSum * 1e3, hm_bench.longWorst * 1e3);
			hm_bench_steps_print();
		}
	}
	pthread_mutex_unlock(&hm_bench_lock);
}

static void
hm_bench_register(void)
{
	static int token_start, token_end;

	notify_register_dispatch("com.hakios.ui_bench.start", &token_start, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
				 ^(int t) { (void)t; hm_bench_window(YES); });
	notify_register_dispatch("com.hakios.ui_bench.end", &token_end, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
				 ^(int t) { (void)t; hm_bench_window(NO); });
	/* the step number: rwtouch sets it as the state of this name and posts it; one serial queue, so the numbers arrive in order */
	notify_register_dispatch("com.hakios.ui_bench.step", &hm_bench_step_token, dispatch_queue_create("hakios.ui_bench.step", DISPATCH_QUEUE_SERIAL),
				 ^(int t) {
					 uint64_t state = 0;

					 if (notify_get_state(t, &state) == NOTIFY_STATUS_OK) hm_bench_step = (unsigned)state;
				 });
}

static unsigned hm_pipelines_total;   /* pipelines built in this process (the hitch lines) */
static unsigned hm_shadow_copies;       /* surface copies by the processor, both ways, never reset (metal_spike) */
static unsigned long long hm_pipe_ns;   /* time in render and compute pipeline builds, the hitch breakdown's "compile" */
static unsigned hm_compute_pipes;

static void
hm_pipe_account(double ms, BOOL compute)
{
	hm_win_note(HM_WIN_PIPE, (unsigned long long)(ms * 1e3));
	__atomic_fetch_add(&hm_pipe_ns, (unsigned long long)(ms * 1e6), __ATOMIC_RELAXED);
	if (compute) __atomic_fetch_add(&hm_compute_pipes, 1, __ATOMIC_RELAXED);
}
static unsigned hm_spec_used, hm_spec_fallback;   /* draws of uber pipelines with a specialised program / on the uber shader itself (the fps report) */
/* (metal_fps) why those fallback draws were: the bytes that choose not known yet, the content's program compiling, 64 contents
 * already; and what the programs cost -- how long each waited on its queue and compiled, the fold's wait, the ones compiled in the
 * draw (metal_specsync) -- since the last line */
static unsigned hm_spec_why[5];
static struct {
	pthread_mutex_t lock;
	unsigned compiled, folds, inDraw;
	uint64_t waitNs, waitMax, compNs, compMax, foldNs, foldMax, drawNs, drawMax;
	uint32_t recent[8];   /* the last 8 compiles' times, queued and in a draw (hm_spec_cheap) */
	unsigned total;
} hm_spec_stat = { PTHREAD_MUTEX_INITIALIZER };

/* the stage cache's misses, one line each as compiled (compiler.cpp: cacheNote): the stage's name, the first 12 hex digits of
 * its key (the same stage compiled again at the next boot has the same key if it is the same stage: a key that changes
 * between boots shows here), "nofile" or "FILE-NOT-BELIEVED" (a file under that key that the loader passed over) */
static void
hm_cache_notes(void)
{
	char note[256];

	while (hakios_metal_cache_note(note, sizeof(note))) {
		hm_print("shader cache: %s\n", note);
	}
}

static void
hm_pipeline_note(double ms)
{
	static unsigned pipelines;
	static double totalMs, worstMs, sinceMs, lastCompileMs;
	static struct timespec last;
	static unsigned long long lastMiss, lastHit;
	struct timespec now;
	unsigned long long hits, seed, misses, compileMs, loadMs, noCache, saveFailed, prefetched, cacheWritten, cacheBytes, cacheFull;
	double at;

	hm_cache_notes();
	hm_pipe_warm_report();
	hm_stitch_report();
	hm_pipe_account(ms, NO);
	pipelines++;
	__atomic_fetch_add(&hm_pipelines_total, 1, __ATOMIC_RELAXED);
	totalMs += ms;
	sinceMs += ms;
	if (ms > worstMs) worstMs = ms;
	clock_gettime(CLOCK_MONOTONIC, &now);
	at = (double)(now.tv_sec - last.tv_sec) + (double)(now.tv_nsec - last.tv_nsec) / 1e9;
	if (last.tv_sec != 0 && at < 5.0) {
		return;
	}
	last = now;
	hakios_metal_compile_stats(&hits, &seed, &misses, &compileMs, &loadMs, &noCache, &saveFailed, &prefetched);
	hakios_metal_cache_write_stats(&cacheWritten, &cacheBytes, &cacheFull);
	hm_print("shader cache: %u pipelines built so far (%.0f ms in all, %.1f ms the slowest); stages: %llu from the cache dir, %llu from the "
		 "seed, %llu compiled (%llu ms), %llu loads took %llu ms, %llu with no cache dir, %llu cache writes failed, %llu written (%llu bytes), %llu skipped (cache full); %llu of the loads from the read-ahead (not the flash); since the last line: %llu hits, %llu compiles, "
		 "%.0f ms in pipelines\n", pipelines, totalMs, worstMs, hits, seed, misses, compileMs, hits + seed, loadMs, noCache, saveFailed, cacheWritten, cacheBytes, cacheFull, prefetched,
		 hits + seed - lastHit, misses - lastMiss, sinceMs);
	lastHit = hits + seed;
	lastMiss = misses;
	sinceMs = 0;
	(void)lastCompileMs;
}

/*
 * boot-arg ccprelink=1 (default 0: nothing is recorded, nothing is prelinked): the render pipelines of the first Control Center
 * pull (ui_bench step 14: two frames of 60-70 ms, backboardd linking about 40 pipelines on first use, 1.5 ms of CPU each) are
 * linked at boot idle instead. Like the function replay above (which it needs: metal_fn_memo and metal_fn_replay on), the
 * pipelines of earlier boots are kept as recipes -- HAKIOS_METAL_CACHE/functions/PROCESS.pipes, one record for each distinct
 * descriptor with the recipes of its two functions, the colour/depth/sample state and the vertex descriptor, and how many
 * were wanted -- and when a fn replay pass for a library ends, the records whose functions that library has are linked, on the
 * replay queue at utility QoS, from the functions the replay put in the memo. A prelinked state waits in a table until a call
 * for the same descriptor (the same function objects, the same recorded state) takes it: each state is handed out once, so
 * what a client gets is what a fresh link would have been; a call with none waiting links as ever. A recipe goes when 4
 * boots did not ask for it. The line "ccprelink:" says what each pass did and each state handed out. This comment is the
 * documentation: ccprelink=; python3 -I tools/bootargs.py --write, then --check.
 */
#define HM_PP_MAX 384
#define HM_PP_AGE 4

struct hm_pp_color { uint32_t format, blend, rgbOp, alphaOp, srcRGB, dstRGB, srcA, dstA, mask; };
struct hm_pp_vattr { uint32_t format, offset, buffer; };
struct hm_pp_vlay { uint32_t stride, step, rate; };
struct hm_pp_desc {   /* what tells one pipeline from another (zero-filled first: compared with memcmp) */
	uint32_t samples, depth, stencil, topology, hasVD, noFS, pad[2];
	struct hm_pp_color color[8];
	struct hm_pp_vattr attr[HM_MAX_VERTEX_ATTRIBUTES];
	struct hm_pp_vlay lay[HM_MAX_VERTEX_ATTRIBUTES];
	char label[64];
};
struct hm_pp_rec {
	uint32_t age, copies, seq, touched;   /* not the identity */
	struct hm_pp_desc d;
	struct fn_recipe vs, fs;
};
struct hm_pp_head { uint32_t magic, size, n, pad; char build[64]; };
#define HM_PP_MAGIC 0x48504d50u

static os_unfair_lock hm_pp_lock = OS_UNFAIR_LOCK_INIT;
static struct hm_pp_rec *hm_pp_list;
static uint32_t hm_pp_n, hm_pp_seqno;
static BOOL hm_pp_dirty, hm_pp_scheduled;
static NSMutableDictionary *hm_pp_have;    /* key -> NSNumber: states made or asked for in this boot (live, handed out, prelinked) */
static NSMutableDictionary *hm_pp_ready;   /* key -> NSMutableArray of prelinked states waiting */
static unsigned hm_pp_hits, hm_pp_unrec[4];   /* [0] descriptor, [1] function not recorded, [3] roundtrip */

static BOOL
hm_pp_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("ccprelink=1") && hm_fn_replay_on() ? 1 : 0;
	return on;
}

/* the descriptor's identity into O; NO when it is not one a record can rebuild */
static BOOL
hm_pp_fill(MTLRenderPipelineDescriptor *d, struct hm_pp_desc *o)
{
	MTLVertexDescriptor *vd = [d vertexDescriptor];
	const char *label = [[d label] UTF8String];
	SEL linked = sel_getUid("vertexLinkedFunctions"), flinked = sel_getUid("fragmentLinkedFunctions"), arch = sel_getUid("binaryArchives");

	memset(o, 0, sizeof(*o));
	if (label != NULL) {
		if (strlen(label) >= sizeof(o->label)) return NO;
		strcpy(o->label, label);
	}
	if ([d vertexFunction] == nil) return NO;
	if (([d respondsToSelector:linked] && ((id (*)(id, SEL))objc_msgSend)(d, linked) != nil) ||
	    ([d respondsToSelector:flinked] && ((id (*)(id, SEL))objc_msgSend)(d, flinked) != nil) ||
	    ([d respondsToSelector:arch] && [((id (*)(id, SEL))objc_msgSend)(d, arch) count] != 0)) return NO;
	o->samples = (uint32_t)[d rasterSampleCount];
	o->depth = (uint32_t)[d depthAttachmentPixelFormat];
	o->stencil = (uint32_t)[d stencilAttachmentPixelFormat];
	o->topology = (uint32_t)[d inputPrimitiveTopology];
	o->noFS = [d fragmentFunction] == nil;
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];

		if (c == nil) continue;
		o->color[i] = (struct hm_pp_color){ (uint32_t)[c pixelFormat], [c isBlendingEnabled] ? 1 : 0, (uint32_t)[c rgbBlendOperation],
			(uint32_t)[c alphaBlendOperation], (uint32_t)[c sourceRGBBlendFactor], (uint32_t)[c destinationRGBBlendFactor],
			(uint32_t)[c sourceAlphaBlendFactor], (uint32_t)[c destinationAlphaBlendFactor], (uint32_t)[c writeMask] };
	}
	o->hasVD = vd != nil;
	for (unsigned i = 0; vd != nil && i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:i];
		MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:i];

		if (a != nil) o->attr[i] = (struct hm_pp_vattr){ (uint32_t)[a format], (uint32_t)[a offset], (uint32_t)[a bufferIndex] };
		if (l != nil) o->lay[i] = (struct hm_pp_vlay){ (uint32_t)[l stride], (uint32_t)[l stepFunction], (uint32_t)[l stepRate] };
	}
	return YES;
}

/* the recipe that made FN (a live call's, kept by the replay's index): NO when FN is not one the memo holds with a recipe */
static BOOL
hm_pp_recipe_of(id fn, struct fn_recipe *out)
{
	BOOL ok = NO;

	if (hm_fr_dir() == NULL) return NO;
	os_unfair_lock_lock(&hm_fn_lock);
	for (NSData *k in hm_fn_table) {
		HMFnMemoEntry *e = [hm_fn_table objectForKey:k];
		NSNumber *at;

		if (e->value != fn) continue;
		at = [hm_fr_index objectForKey:k];
		if (at != nil && [at unsignedIntValue] < hm_fr_n) {
			*out = hm_fr_list[[at unsignedIntValue]];
			out->age = 0;
			out->seq = 0;
			ok = YES;
		}
		break;
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	return ok;
}

/* the function a recipe makes in LIBRARY (the replay's memo entry, retained), or nil when this library has not got it */
static id
hm_pp_function(id library, const struct fn_recipe *r)
{
	NSString *name = [NSString stringWithUTF8String:r->name];
	NSString *spec = [NSString stringWithUTF8String:r->spec] ?: @"";
	BOOL ok = NO;
	NSData *air = nil, *key;
	NSArray *declared;
	MTLFunctionConstantValues *values;

	if (name == nil || r->kind == 0xff) return nil;
	declared = hm_fn_declared(library, name, &ok, &air);
	if (!ok || [air length] != sizeof(r->air) || memcmp([air bytes], r->air, sizeof(r->air)) != 0 || [declared count] != r->ndecl) return nil;
	values = [[[MTLFunctionConstantValues alloc] init] autorelease];
	for (unsigned j = 0; j < r->nconst; j++) {
		[values setConstantValue:r->c[j].bytes type:(MTLDataType)r->c[j].type atIndex:r->c[j].index];
	}
	key = hm_fn_make_key(library, name, values, r->kind == 1, r->kind == 1 ? spec : nil, r->kind == 1 ? (NSUInteger)r->options : 0, NULL);
	return key != nil ? [hm_fn_lookup(key) autorelease] : nil;
}

static NSData *
hm_pp_key(const struct hm_pp_desc *d, id vs, id fs)
{
	NSMutableData *k = [NSMutableData dataWithBytes:d length:sizeof(*d)];
	uintptr_t p[2] = { (uintptr_t)vs, (uintptr_t)fs };

	[k appendBytes:p length:sizeof(p)];
	return k;
}

static void
hm_pp_save_now(void)
{
	struct hm_pp_head head;
	struct hm_pp_rec *copy;
	uint32_t n;
	char path[600], tmp[640];
	const char *dir = hm_fr_dir();
	int fd, ok;

	if (dir == NULL) return;
	os_unfair_lock_lock(&hm_pp_lock);
	hm_pp_dirty = hm_pp_scheduled = NO;
	n = hm_pp_n;
	copy = (struct hm_pp_rec *)malloc((n != 0 ? n : 1) * sizeof(*copy));
	if (copy != NULL) memcpy(copy, hm_pp_list, (size_t)n * sizeof(*copy));
	os_unfair_lock_unlock(&hm_pp_lock);
	if (copy == NULL) return;
	memset(&head, 0, sizeof(head));
	head.magic = HM_PP_MAGIC;
	head.size = (uint32_t)sizeof(struct hm_pp_rec);
	head.n = n;
	strlcpy(head.build, hm_stitch_os_build(), sizeof(head.build));
	snprintf(path, sizeof(path), "%s/%s.pipes", dir, hm_fr_process);
	snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
	unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0600);
	ok = fd >= 0 && write(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) &&
	     (n == 0 || write(fd, copy, (size_t)n * sizeof(*copy)) == (ssize_t)((size_t)n * sizeof(*copy)));
	if (fd >= 0) close(fd);
	if (ok && rename(tmp, path) == 0) hm_print("ccprelink: wrote %u pipeline recipes\n", n);
	else {
		hm_print("ccprelink: the pipeline recipes could not be written (errno %d)\n", errno);
		unlink(tmp);
	}
	free(copy);
}

/* loads the file once (this boot's records are added after them); called with no lock held */
static void
hm_pp_load(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		const char *dir = hm_fr_dir();
		char path[600];
		struct hm_pp_head head;
		int fd;

		hm_pp_list = (struct hm_pp_rec *)calloc(HM_PP_MAX, sizeof(struct hm_pp_rec));
		hm_pp_have = [[NSMutableDictionary alloc] init];
		hm_pp_ready = [[NSMutableDictionary alloc] init];
		if (dir == NULL || hm_pp_list == NULL) return;
		snprintf(path, sizeof(path), "%s/%s.pipes", dir, hm_fr_process);
		fd = open(path, O_RDONLY);
		if (fd < 0) return;
		if (read(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) && head.magic == HM_PP_MAGIC && head.size == sizeof(struct hm_pp_rec) &&
		    head.n <= HM_PP_MAX && strncmp(head.build, hm_stitch_os_build(), sizeof(head.build)) == 0 &&
		    read(fd, hm_pp_list, (size_t)head.n * sizeof(struct hm_pp_rec)) == (ssize_t)((size_t)head.n * sizeof(struct hm_pp_rec))) {
			uint32_t kept = 0;

			for (uint32_t i = 0; i < head.n; i++) {
				if (hm_pp_list[i].age + 1 >= HM_PP_AGE) continue;
				hm_pp_list[kept] = hm_pp_list[i];
				hm_pp_list[kept].age++;
				hm_pp_list[kept].touched = 0;
				kept++;
			}
			hm_pp_n = kept;
			hm_print("ccprelink: %u pipeline recipes recorded by earlier boots (%u dropped as unused)\n", kept, head.n - kept);
		} else {
			hm_print("ccprelink: the pipeline recipe file is not used (size, build or layout differ)\n");
		}
		close(fd);
	});
}

/* a client asked for the pipeline of DESC (functions VS, FS): kept in the records (age 0, how many were asked this boot), and
 * counted as made; saved a little later */
static void
hm_pp_note(const struct hm_pp_desc *d, const struct fn_recipe *vsr, const struct fn_recipe *fsr, NSData *key)
{
	uint32_t i;
	BOOL schedule = NO;

	os_unfair_lock_lock(&hm_pp_lock);
	for (i = 0; i < hm_pp_n; i++) {
		if (memcmp(&hm_pp_list[i].d, d, sizeof(*d)) == 0 && fn_recipe_same(&hm_pp_list[i].vs, vsr) &&
		    (d->noFS || fn_recipe_same(&hm_pp_list[i].fs, fsr))) break;
	}
	if (i == hm_pp_n) {
		if (hm_pp_n < HM_PP_MAX) hm_pp_n++;
		else {   /* full: the longest unused goes */
			uint32_t worst = 0;

			for (uint32_t j = 1; j < hm_pp_n; j++) {
				if (hm_pp_list[j].age > hm_pp_list[worst].age) worst = j;
			}
			i = worst;
		}
		memset(&hm_pp_list[i], 0, sizeof(hm_pp_list[i]));
		hm_pp_list[i].d = *d;
		hm_pp_list[i].vs = *vsr;
		if (!d->noFS) hm_pp_list[i].fs = *fsr;
		hm_pp_dirty = YES;
	}
	if (!hm_pp_list[i].touched) {
		hm_pp_list[i].touched = 1;
		hm_pp_list[i].copies = 0;
		hm_pp_list[i].seq = ++hm_pp_seqno;
		hm_pp_dirty = YES;
	}
	if (hm_pp_list[i].copies < 4) {
		hm_pp_list[i].copies++;
		hm_pp_dirty = YES;
	}
	if (hm_pp_list[i].age != 0) {
		hm_pp_list[i].age = 0;
		hm_pp_dirty = YES;
	}
	if (hm_pp_dirty && !hm_pp_scheduled) schedule = hm_pp_scheduled = YES;
	os_unfair_lock_unlock(&hm_pp_lock);
	os_unfair_lock_lock(&hm_fn_lock);
	[hm_pp_have setObject:@([[hm_pp_have objectForKey:key] unsignedIntValue] + 1) forKey:key];
	os_unfair_lock_unlock(&hm_fn_lock);
	if (schedule) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hm_pp_save_now(); });
	}
}

/* the descriptor of a client's call: YES with a state to hand out in *TAKEN (retained, autoreleased; nil: link as ever) when
 * ccprelink is on and the descriptor is one a record can describe; the call is noted either way */
static BOOL
hm_pp_enter(MTLRenderPipelineDescriptor *descriptor, id *taken, struct hm_pp_desc *d, struct fn_recipe *vsr, struct fn_recipe *fsr, NSData **key)
{
	id vs, fs;

	*taken = nil;
	if (!hm_pp_on() || descriptor == nil || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) return NO;
	vs = [descriptor vertexFunction];
	fs = [descriptor fragmentFunction];
	hm_pp_load();
	if (hm_pp_list == NULL) return NO;
	if (!hm_pp_fill(descriptor, d)) {
		__atomic_fetch_add(&hm_pp_unrec[0], 1, __ATOMIC_RELAXED);
		return NO;
	}
	memset(fsr, 0, sizeof(*fsr));
	if (!hm_pp_recipe_of(vs, vsr) || (fs != nil && !hm_pp_recipe_of(fs, fsr))) {
		__atomic_fetch_add(&hm_pp_unrec[1], 1, __ATOMIC_RELAXED);
		return NO;
	}
	*key = hm_pp_key(d, vs, fs);
	os_unfair_lock_lock(&hm_fn_lock);
	{
		NSMutableArray *a = [hm_pp_ready objectForKey:*key];

		if ([a count] != 0) {
			*taken = [[a lastObject] retain];   /* (+1: what a new... method returns; the table's reference goes below) */
			[a removeLastObject];
			hm_pp_hits++;
		}
	}
	os_unfair_lock_unlock(&hm_fn_lock);
	if (*taken != nil && hm_pp_hits <= 80) {
		hm_print("ccprelink: used the prelinked %s + %s (%u used so far, t=%.1f s)\n", [[vs name] UTF8String], fs != nil ? [[fs name] UTF8String] : "-", hm_pp_hits, hm_fn_since());
	}
	return YES;
}

/* The prelink pass for LIBRARY: its end, on the replay queue. Each record with its functions in this library and fewer states
 * made or asked for than it was wanted gets states linked (the descriptor rebuilt from the record, and read back to be the
 * record's own, or the record is left). A pass for a library the records are not for does nothing. */
static void
hm_pp_prelink(id library)
{
	struct hm_pp_rec *list;
	uint32_t n;
	unsigned made = 0, skipped = 0, failed = 0, mine = 0;
	unsigned long long t0;
	double began;
	id device;

	if (!hm_pp_on()) return;
	t0 = hm_stitch_now_us();
	began = hm_fn_since();
	device = [library respondsToSelector:@selector(device)] ? [library device] : nil;
	if (device == nil || ![device isKindOfClass:[HakiosMetalDevice class]]) return;
	hm_pp_load();
	if (hm_pp_list == NULL) return;
	pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
	os_unfair_lock_lock(&hm_pp_lock);
	n = hm_pp_n;
	list = (struct hm_pp_rec *)malloc((n != 0 ? n : 1) * sizeof(*list));
	if (list != NULL) memcpy(list, hm_pp_list, (size_t)n * sizeof(*list));
	os_unfair_lock_unlock(&hm_pp_lock);
	if (list == NULL || n == 0) {
		free(list);
		return;
	}
	qsort_b(list, n, sizeof(*list), ^int(const void *a, const void *b) {
		uint32_t x = ((const struct hm_pp_rec *)a)->touched ? ((const struct hm_pp_rec *)a)->seq : 0, y = ((const struct hm_pp_rec *)b)->touched ? ((const struct hm_pp_rec *)b)->seq : 0;

		return x < y ? -1 : x > y ? 1 : 0;
	});
	for (uint32_t i = 0; i < n; i++) @autoreleasepool {
		const struct hm_pp_rec *r = &list[i];
		id vs = hm_pp_function(library, &r->vs), fs = r->d.noFS ? nil : hm_pp_function(library, &r->fs);
		NSData *key;
		unsigned have, want = r->copies;

		if (vs == nil || (!r->d.noFS && fs == nil)) continue;
		mine++;
		key = hm_pp_key(&r->d, vs, fs);
		for (;;) {
			MTLRenderPipelineDescriptor *d;
			struct hm_pp_desc back;
			NSError *error = nil;
			id state;

			os_unfair_lock_lock(&hm_fn_lock);
			have = [[hm_pp_have objectForKey:key] unsignedIntValue];
			os_unfair_lock_unlock(&hm_fn_lock);
			if (have >= want || !hm_pp_on()) {
				if (have >= want) skipped++;
				break;
			}
			d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
			[d setVertexFunction:vs];
			if (fs != nil) [d setFragmentFunction:fs];
			if (r->d.label[0] != 0) [d setLabel:[NSString stringWithUTF8String:r->d.label]];
			[d setRasterSampleCount:r->d.samples];
			[d setDepthAttachmentPixelFormat:(MTLPixelFormat)r->d.depth];
			[d setStencilAttachmentPixelFormat:(MTLPixelFormat)r->d.stencil];
			[d setInputPrimitiveTopology:(MTLPrimitiveTopologyClass)r->d.topology];
			for (unsigned c = 0; c < 8; c++) {
				MTLRenderPipelineColorAttachmentDescriptor *a = [[d colorAttachments] objectAtIndexedSubscript:c];
				const struct hm_pp_color *k = &r->d.color[c];

				[a setPixelFormat:(MTLPixelFormat)k->format];
				[a setBlendingEnabled:k->blend != 0];
				[a setRgbBlendOperation:(MTLBlendOperation)k->rgbOp];
				[a setAlphaBlendOperation:(MTLBlendOperation)k->alphaOp];
				[a setSourceRGBBlendFactor:(MTLBlendFactor)k->srcRGB];
				[a setDestinationRGBBlendFactor:(MTLBlendFactor)k->dstRGB];
				[a setSourceAlphaBlendFactor:(MTLBlendFactor)k->srcA];
				[a setDestinationAlphaBlendFactor:(MTLBlendFactor)k->dstA];
				[a setWriteMask:(MTLColorWriteMask)k->mask];
			}
			if (r->d.hasVD) {
				MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];

				for (unsigned v = 0; v < HM_MAX_VERTEX_ATTRIBUTES; v++) {
					MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:v];
					MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:v];

					[a setFormat:(MTLVertexFormat)r->d.attr[v].format];
					[a setOffset:r->d.attr[v].offset];
					[a setBufferIndex:r->d.attr[v].buffer];
					[l setStride:r->d.lay[v].stride];
					[l setStepFunction:(MTLVertexStepFunction)r->d.lay[v].step];
					[l setStepRate:r->d.lay[v].rate];
				}
				[d setVertexDescriptor:vd];
			}
			if (!hm_pp_fill(d, &back) || memcmp(&back, &r->d, sizeof(back)) != 0) {
				__atomic_fetch_add(&hm_pp_unrec[3], 1, __ATOMIC_RELAXED);
				failed++;
				break;
			}
			state = [(HakiosMetalDevice *)device hakiosRenderPipelineTimed:d error:&error];
			if (state == nil) {
				failed++;
				break;
			}
			os_unfair_lock_lock(&hm_fn_lock);
			{
				NSMutableArray *a = [hm_pp_ready objectForKey:key];

				if (a == nil) {
					a = [NSMutableArray array];
					[hm_pp_ready setObject:a forKey:key];
				}
				[a addObject:state];
				[state release];   /* (made +1: the table holds it now) */
				[hm_pp_have setObject:@(have + 1) forKey:key];
			}
			os_unfair_lock_unlock(&hm_fn_lock);
			made++;
		}
	}
	free(list);
	hm_print("ccprelink: library %p: %u pipelines linked ahead of use in %llu ms, %u records already made or asked for, %u failed (%u of the records are this library's; "
		 "t=%.1f..%.1f s; not recorded so far: %u descriptor, %u function, %u roundtrip)\n", (void *)library, made, (hm_stitch_now_us() - t0) / 1000, skipped, failed, mine, began,
		 hm_fn_since(), hm_pp_unrec[0], hm_pp_unrec[1], hm_pp_unrec[3]);
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	struct timespec began;
	struct hm_pp_desc ppd;
	struct fn_recipe ppvs, ppfs;
	NSData *ppkey = nil;
	id ppTaken = nil;
	BOOL ppNote = hm_pp_enter(descriptor, &ppTaken, &ppd, &ppvs, &ppfs, &ppkey);

	if (ppTaken != nil) {   /* (ccprelink=1) linked at boot idle: handed out once */
		hm_pp_note(&ppd, &ppvs, &ppfs, ppkey);
		return ppTaken;
	}
	clock_gettime(CLOCK_MONOTONIC, &began);
	id made = [self hakiosRenderPipelineTimed:descriptor error:error];
	if (made != nil && ppNote) hm_pp_note(&ppd, &ppvs, &ppfs, ppkey);
	{
		struct timespec done;

		clock_gettime(CLOCK_MONOTONIC, &done);
		if (made != nil) {
			hm_pipeline_note((double)(done.tv_sec - began.tv_sec) * 1e3 + (double)(done.tv_nsec - began.tv_nsec) / 1e6);
		}
	}
	return made;
}

- (id)hakiosRenderPipelineTimed:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self hakiosRenderPipelineTimed:descriptor additional:nil error:error];
}

/* ADDITIONAL: the additional binary functions of -[MTLRenderPipelineState newRenderPipelineStateWithAdditionalBinaryFunctions:
 * error:] (every one the pipeline derived from has, then the new ones), linked after the descriptor's own (hm_linked_of) */
- (id)hakiosRenderPipelineTimed:(MTLRenderPipelineDescriptor *)descriptor additional:(NSArray *)additional error:(NSError **)error
{
	SEL bitcode = sel_getUid("bitcodeData");
	NSMutableArray *linkedOrder = [NSMutableArray array];
	NSString *why = [self hakiosRenderPipelineWhy:descriptor];
	id vs, fs;
	NSData *vsAir, *fsAir;
	hakios_metal_program *program;
	unsigned format;

	hm_describe_function([descriptor fragmentFunction]);
	if (why != nil) {
		return [self hakiosRefuse:error what:"a render pipeline" why:why];
	}
	if (!hakios_metal_has_compiler()) {
		return [self hakiosRefuse:error what:"a render pipeline" why:@"libhakios-metal was built without the compiler (make ios MESA=1)"];
	}
	vs = [descriptor vertexFunction];
	fs = [descriptor fragmentFunction];
	if (![vs respondsToSelector:bitcode] || (fs != nil && ![fs respondsToSelector:bitcode])) {
		return [self hakiosRefuse:error what:"a render pipeline"
				      why:@"a function does not answer bitcodeData, so its AIR cannot be read (not an _MTLFunction of this Metal?)"];
	}
	vsAir = hm_bitcode_for(vs, [descriptor label], YES);
	fsAir = fs != nil ? hm_bitcode_for(fs, [descriptor label], NO) : nil;   /* nil: the built-in fragment function */
	if (vsAir == nil || [vsAir length] == 0 || (fs != nil && (fsAir == nil || [fsAir length] == 0))) {
		return [self hakiosRefuse:error what:"a render pipeline"
				      why:[NSString stringWithFormat:@"%@ or %@ has no bitcode", [vs name], [fs name]]];
	}
	format = (unsigned)[[[descriptor colorAttachments] objectAtIndexedSubscript:0] pixelFormat];
	{
		hakios_metal_constant vsConstants[64], fsConstants[64];
		unsigned vsCount = hm_function_constants(vs, vsConstants, 64), fsCount = hm_function_constants(fs, fsConstants, 64);

		hakios_metal_linked linked[HM_MAX_LINKED];
		NSMutableArray *keep = [NSMutableArray array];
		const unsigned linkedCount = hm_linked_of(descriptor, [descriptor label], linked, HM_MAX_LINKED, keep, additional, linkedOrder);

		if (linkedCount != 0) {
			static unsigned told;

			if (told++ < 8) {
				NSMutableString *names = [NSMutableString string];

				for (unsigned i = 0; i < linkedCount; i++) {
					[names appendFormat:@" %s (%zu bytes of AIR)", linked[i].name, linked[i].size];
				}
				hm_print("a render pipeline, %s + %s, links%s\n", [[vs name] UTF8String], [[fs name] UTF8String], [names UTF8String]);
			}
			program = hakios_metal_program_new_bitcode_linked([vsAir bytes], [vsAir length], vsConstants, vsCount,
									  fsAir != nil ? [fsAir bytes] : NULL, fsAir != nil ? [fsAir length] : 0, fsConstants,
									  fsCount, linked, linkedCount, format);
		} else {
			program = hakios_metal_program_new_bitcode_constants([vsAir bytes], [vsAir length], vsConstants, vsCount,
									     fsAir != nil ? [fsAir bytes] : NULL, fsAir != nil ? [fsAir length] : 0,
									     fsConstants, fsCount, format);
		}
		if (program != NULL) {
			hm_dump_function("vs", vs, "metal_dump=fn", vsConstants, vsCount);
			if (fs != nil) hm_dump_function("fs", fs, "metal_dump=fn", fsConstants, fsCount);
		}
		if (program == NULL) {
			/* the core's sentence, passed through: the stage and the construct it refused, or the format by name -- and the
			 * fragment function's constants, which decide what it is */
			NSMutableString *fc = [NSMutableString string];

			for (unsigned i = 0; i < fsCount; i++) {
				if (fsConstants[i].bits != 0 || fsConstants[i].bits_hi != 0) [fc appendFormat:@" %u=%llu+%llu<<64", fsConstants[i].index, (unsigned long long)fsConstants[i].bits, (unsigned long long)fsConstants[i].bits_hi];
			}
			hm_dump_refused("vs", vs);
			hm_dump_refused("fs", fs);
			for (unsigned i = 0; i < linkedCount; i++) {
				hm_print("airdump of the linked %s follows\n", linked[i].name);
				hm_air_dump_bytes(linked[i].bitcode, linked[i].size);
			}
			if (linkedCount != 0 && fsAir != nil) {
				hm_print("airdump of the fragment function %s follows\n", [[fs name] UTF8String]);
				hm_air_dump_bytes([fsAir bytes], [fsAir length]);
			}
			return [self hakiosRefuse:error what:"a render pipeline"
					      why:[NSString stringWithFormat:@"%@ + %@ for pixel format %u (fragment constants not 0:%@): %s", [vs name], [fs name],
							       format, fc, hakios_metal_error()]];
		}
	}
	hakios_metal_program_set_samples(program, (unsigned)[descriptor rasterSampleCount]);   /* 1, 2 or 4: judged above */
	if (!hm_set_vertex_descriptor(program, [descriptor vertexDescriptor])) {
		NSString *why2 = [NSString stringWithFormat:@"the vertex descriptor: %s", hakios_metal_error()];
		hakios_metal_program_free(program);
		return [self hakiosRefuse:error what:"a render pipeline" why:why2];
	}
	{
		MTLRenderPipelineColorAttachmentDescriptor *c0 = [[descriptor colorAttachments] objectAtIndexedSubscript:0];

		hakios_metal_program_set_blend(program, [c0 isBlendingEnabled] ? 1 : 0, (unsigned)[c0 rgbBlendOperation], (unsigned)[c0 alphaBlendOperation],
					       (unsigned)[c0 sourceRGBBlendFactor], (unsigned)[c0 destinationRGBBlendFactor],
					       (unsigned)[c0 sourceAlphaBlendFactor], (unsigned)[c0 destinationAlphaBlendFactor], (unsigned)[c0 writeMask]);
		for (unsigned i = 1; i < 8; i++) {
			MTLRenderPipelineColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];

			if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid) {
				continue;
			}
			hakios_metal_program_set_blend_at(program, i, [c isBlendingEnabled] ? 1 : 0, (unsigned)[c rgbBlendOperation],
							  (unsigned)[c alphaBlendOperation], (unsigned)[c sourceRGBBlendFactor],
							  (unsigned)[c destinationRGBBlendFactor], (unsigned)[c sourceAlphaBlendFactor],
							  (unsigned)[c destinationAlphaBlendFactor], (unsigned)[c writeMask]);
		}
	}
	{
		NSString *fetches = hm_vertex_descriptor_fetch([descriptor vertexDescriptor]);

		if (fetches != nil) {
			hm_print("%s fetches through %s\n", hakios_metal_program_name(program), [fetches UTF8String]);
		}
	}
	{
		/* the fragment function's constants beside the line: one function (fixed_frag_lph_cph) is most of what
		 * CoreAnimation draws, and its constants are what tell one of its pipelines from another in a log */
		hakios_metal_constant fc[64];
		unsigned count = hm_function_constants([descriptor fragmentFunction], fc, 64);
		NSMutableString *set = [NSMutableString string];
		NSMutableString *zero = [NSMutableString string];

		for (unsigned i = 0; i < count; i++) {
			if (fc[i].bits != 0 || fc[i].bits_hi != 0) [set appendFormat:@" %u=%llu%@", fc[i].index, (unsigned long long)fc[i].bits,
									   fc[i].bits_hi != 0 ? [NSString stringWithFormat:@"+%llu<<64", (unsigned long long)fc[i].bits_hi] : @""];
			else [zero appendFormat:@",%u", fc[i].index];
		}
		hm_note_constants(program, set);
		if (hm_tracing()) {
			/* the module this Metal hands over is the function already specialised (a few KB, not the library's
			 * 100), so its size and hash, not the library's, say which code a pipeline runs */
			NSData *air = hm_bitcode_for([descriptor fragmentFunction], [descriptor label], NO);
			uint32_t h = 2166136261u;
			const uint8_t *b = (const uint8_t *)[air bytes];

			for (NSUInteger i = 0; i < [air length]; i++) h = (h ^ b[i]) * 16777619u;
			hm_print("trace: %s (%p) defines %u constants; the zero ones%s; fragment bitcode %lu bytes, fnv %08x\n", hakios_metal_program_name(program),
				 (void *)program, count, [zero UTF8String], (unsigned long)[air length], h);
			/* boot-arg metal_dump=FNV (a diagnostic): that module's bytes into the log in hex, for the host's own
			 * front end and compiler to take apart. What it prints is the system's code: it stays in the log. */
			{
				char args[1024] = {0}, *at;
				size_t size = sizeof(args) - 1;

				if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=")) != NULL &&
				    (uint32_t)strtoul(at + 11, NULL, 16) == h) {
					for (NSUInteger o = 0; o < [air length]; o += 64) {
						char line[160];
						size_t n = 0;

						for (NSUInteger i = o; i < o + 64 && i < [air length]; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", b[i]);
						hm_print("dump %08x %06lx %s\n", h, (unsigned long)o, line);
					}
				}
			}
		}
		{
			/* the compiler's own account of the hot stages: instruction words (ir3), full and half registers (the wave count a core runs
			 * falls as they rise), private memory a fiber (a spill) -- with a fragment stage of 300 words or more only, the rest being cheap */
			int vf = 0, vh = 0, ff = 0, fh = 0;
			unsigned vp = 0, fp = 0, vb = 0, fb = 0;
			const unsigned fw = hakios_metal_program_stage_words(program, 1);

			hakios_metal_program_stage_regs(program, 0, &vf, &vh, &vp, &vb);
			hakios_metal_program_stage_regs(program, 1, &ff, &fh, &fp, &fb);
			if (fw >= 300 || fp != 0 || vp != 0) {
				hm_print("ir3: %s: vertex %u words, %d full and %d half registers, %u bytes of private memory; fragment %u words, %d full and %d half "
					 "registers, %u bytes of private memory (spills), branch stack %u\n", hakios_metal_program_name(program),
					 hakios_metal_program_stage_words(program, 0), vf, vh, vp, fw, ff, fh, fp, fb);
				hm_print("ir3 mix: %s: vertex %s | fragment %s\n", hakios_metal_program_name(program),
					 hakios_metal_program_stage_mix(program, 0), hakios_metal_program_stage_mix(program, 1));
			}
		}
		hm_print("linked %s (%p) for pixel format %u: the vertex stage binds %u resources, the fragment stage %u; fragment constants not 0:%s\n",
			 hakios_metal_program_name(program), (void *)program, format, hakios_metal_program_resource_count(program, 0),
			 hakios_metal_program_resource_count(program, 1), [set UTF8String]);
		hm_rbtrace_pipeline(hakios_metal_program_name(program), descriptor, fs);
	}
	{
		HakiosMetalRenderPipelineState *state = [[HakiosMetalRenderPipelineState alloc] initWithHakiosDevice:self program:program descriptor:descriptor];
		hakios_metal_constant fc[64];
		unsigned count = fs != nil ? hm_function_constants(fs, fc, 64) : 0;

		if (state != nil && hm_fnptr_render_on()) {
			[state hakiosKeepLinked:linkedOrder additional:additional descriptor:descriptor];
			if ([additional count] != 0) {
				hm_print("fnptr: %s made with %lu additional binary functions: %u functions linked in all, handles 1 to %u\n",
					 hakios_metal_program_name(program), (unsigned long)[additional count], (unsigned)[linkedOrder count], (unsigned)[linkedOrder count]);
			}
		}
		if (state != nil && fsAir != nil) [state hakiosKeepFragment:fsAir constants:fc count:count];
		return state;
	}
}

/* reflection comes out of Metal's compiler, which this device has not got; nil, as for compute */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}

/* The handler forms are answered synchronously, inside the call: Metal promises only that the handler runs, not when,
 * and the earlier plug-in measured the alternative -- a form left to the base class sends to a nil compiler, returns,
 * and the handler never runs; a client building its pipelines asynchronously then waits for ever, the one failure no
 * log shows. The state is released after the handler, which has retained it if it wants it. */
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
			   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	if (handler != NULL && hm_async_pipelines()) {
		/* off the caller's thread: a miss is a compile of seconds (shader cache line: 280 compiles, 103 s in a boot), which the
		 * window server's frame must not wait for when it asked for the pipeline asynchronously. A serial queue (the compiler
		 * is one); the descriptor is copied, the caller may change its own once this returns. */
		static dispatch_queue_t queue;
		static dispatch_once_t once;
		MTLRenderPipelineDescriptor *copy = [descriptor copy];
		MTLNewRenderPipelineStateCompletionHandler h = [handler copy];

		dispatch_once(&once, ^{ queue = dispatch_queue_create("hakios-metal.pipelines", DISPATCH_QUEUE_SERIAL); });
		dispatch_async(queue, ^{
			NSError *e = nil;
			id st = [self newRenderPipelineStateWithDescriptor:copy error:&e];

			h(st, e);
			[st release];
			[copy release];
			[h release];
		});
		return;
	}
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			   completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	if (handler != NULL && hm_async_pipelines()) {
		static dispatch_queue_t queue;
		static dispatch_once_t once;
		MTLRenderPipelineDescriptor *copy = [descriptor copy];
		MTLNewRenderPipelineStateWithReflectionCompletionHandler h = [handler copy];

		dispatch_once(&once, ^{ queue = dispatch_queue_create("hakios-metal.pipelines.r", DISPATCH_QUEUE_SERIAL); });
		dispatch_async(queue, ^{
			NSError *e = nil;
			id st = [self newRenderPipelineStateWithDescriptor:copy options:options reflection:NULL error:&e];

			h(st, nil, e);
			[st release];
			[copy release];
			[h release];
		});
		return;
	}
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
	[state release];
}

/* The mesh and tile forms are _MTLDevice's own, and the mesh ones RE-ENTER the plain forms above on self with a render
 * descriptor derived from the mesh descriptor (the earlier plug-in read those four entry points): inherited, they would
 * hand a mesh pipeline to the vertex-plus-fragment builder and get something compiled rather than a refusal. Overridden
 * to refuse by name, every form, handlers called at once with the error. */
- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosRefuse:error what:"a mesh render pipeline" why:@"mesh and object stages are not served; vertex + fragment pipelines are"];
}

- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosRefuse:error what:"a tile render pipeline"
			      why:@"tile shaders and imageblocks are Apple-GPU tile memory; this GPU draws straight to memory (sysmem) and has none"];
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

/* Metal source needs Metal's own compiler service, which this device has not got; what it compiles is AIR out of a
 * .metallib, and that road (newLibraryWithData:, newLibraryWithFile:) is the base class's and works */
/* Metal Shading Language source is Metal's own to compile into AIR: _MTLDevice sends it to MTLCompilerService, which
 * runs under launchd, and the library that comes back holds AIR like any .metallib, which this plug-in's compiler then
 * takes function by function (bitcodeData). Without the service -- a program run before launchd -- there is no library,
 * and the base's NSError says so. */
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error
{
	NSError *mine = nil;
	id library;

	/* (every process that asks, once: the compiler service's work is what the stitched cache cannot save) */
	HM_ONCE("a library from source requested by %s (pid %d), %lu characters: Metal's compiler service compiles it, nothing caches it here\n",
		getprogname(), (int)getpid(), (unsigned long)[source length]);
	library = [super newLibraryWithSource:source options:options error:&mine];
	if (library == nil) {
		hm_print("refused: a library from source: Metal's compiler service gave none: %s\n",
			 mine != nil ? [[mine localizedDescription] UTF8String] : "no error said");
	}
	if (error != NULL) {
		*error = mine;
	}
	return library;
}

/* A stitched library -- a graph of visible functions made into one, as RenderBox wraps IconRendering's glass effects
 * into custom_fn -- is the base class's to make (Metal's compiler service makes AIR of the graph); said here, what came
 * of it, since a pipeline then links its functions (hm_linked_of) */
- (id)newLibraryWithStitchedDescriptor:(id)descriptor error:(NSError **)error
{
	struct objc_super up = { self, [self superclass] };
	NSError *mine = nil;
	id library = nil;
	struct stitch_key key;
	const char *dir = hm_stitch_cache_on() ? hm_stitch_dir() : NULL;
	BOOL cacheable = NO, hit = NO;

	stitch_key_init(&key);
	__atomic_fetch_add(&hm_stitch_requests, 1, __ATOMIC_RELAXED);
	if (dir != NULL) {
		cacheable = hm_stitch_key_of(&key, descriptor);
	}
	if (cacheable) {
		uint8_t *bytes = NULL;
		size_t length = 0;
		const char *why = "";

		if (stitch_cache_load(dir, &key, &bytes, &length, &why) == 0) {
			dispatch_data_t data = dispatch_data_create(bytes, length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
			NSError *rebuildError = nil;

			library = ((id (*)(struct objc_super *, SEL, dispatch_data_t, NSError **))objc_msgSendSuper)(&up, @selector(newLibraryWithData:error:),
												     data, &rebuildError);
			dispatch_release(data);
			free(bytes);
			hit = library != nil;
			if (!hit) {
				hm_print("stitch cache: a cached library did not load (%s); asking the compiler service\n",
					 rebuildError != nil ? [[rebuildError localizedDescription] UTF8String] : "no error said");
			}
		}
	}
	if (hit) {
		__atomic_fetch_add(&hm_stitch_hits, 1, __ATOMIC_RELAXED);
	} else {
		unsigned long long began = hm_stitch_now_us();

		if ([[self superclass] instancesRespondToSelector:_cmd]) {
			library = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(&up, _cmd, descriptor, &mine);
		}
		__atomic_fetch_add(&hm_stitch_baseUs, hm_stitch_now_us() - began, __ATOMIC_RELAXED);
		__atomic_fetch_add(cacheable ? &hm_stitch_misses : &hm_stitch_uncached, 1, __ATOMIC_RELAXED);
		if (cacheable && library != nil) {
			const char *how = "none";
			NSData *bytes = hm_stitch_bytes_of(library, dir, &how);
			BOOL saved = NO;

			if (bytes != nil && [bytes length] <= STITCH_CACHE_MAX_ENTRY) {
				dispatch_data_t data = dispatch_data_create([bytes bytes], [bytes length], NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
				NSError *rebuildError = nil;
				id again = ((id (*)(struct objc_super *, SEL, dispatch_data_t, NSError **))objc_msgSendSuper)(&up, @selector(newLibraryWithData:error:),
													       data, &rebuildError);

				dispatch_release(data);
				/* (kept only when Metal rebuilds the same library from the bytes: the function names, and each one's bitcode) */
				if (hm_stitch_same_library(library, again)) {
					saved = stitch_cache_save(dir, &key, [bytes bytes], [bytes length]) == 0;
				} else {
					static unsigned toldDiffer;

					if (toldDiffer++ < 3) {
						hm_print("stitch cache: the library rebuilt from its %s bytes (%lu) is not the original; not cached\n", how, (unsigned long)[bytes length]);
					}
				}
				[again release];
			}
			__atomic_fetch_add(saved ? &hm_stitch_saved : &hm_stitch_saveFailed, 1, __ATOMIC_RELAXED);
		}
	}
	stitch_key_free(&key);
	{
		static unsigned told;

		if (told++ < 6) {
			hm_print("a stitched library (%lu functions, %lu graphs): %s%s\n",
			    (unsigned long)[[descriptor functions] count], (unsigned long)[[descriptor functionGraphs] count],
			    library != nil ? (hit ? "from the cache; its functions: " : "made; its functions: ") : "NONE: ",
			    library != nil ? [[[library functionNames] componentsJoinedByString:@", "] UTF8String]
					   : mine != nil ? [[mine localizedDescription] UTF8String]
							 : "the base class does not make them");
		}
	}
	hm_stitch_report();
	if (error != NULL) {
		*error = mine;
	}
	return library;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
	   completionHandler:(MTLNewLibraryCompletionHandler)handler
{
	NSError *error = nil;
	id library = [self newLibraryWithSource:source options:options error:&error];

	if (handler != NULL) {
		handler(library, error);
	}
}

/* --- textures --- */

/* The number a texture (gpuResourceID, uniqueIdentifier, gpuHandle) is told apart by for as long as it lives. A counter,
 * never the object's address: the allocator reuses addresses, and UIKit's image caches key on this number, so a texture
 * at a dead one's address would be served the dead one's picture. From 1, so that 0 stays "never set". */
static uint64_t
hm_next_resource_id(void)
{
	static uint64_t next;

	return __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
}

/* a format this device does not serve is named by Metal's own table, once each: the hero wallpaper asked for 550, a
 * number no header of the SDK in use has */
static void
hm_name_format(unsigned format)
{
	static unsigned named[16];
	static unsigned named_count;
	const char *(*get_name)(NSUInteger);

	for (unsigned i = 0; i < named_count; i++)
		if (named[i] == format)
			return;
	if (named_count >= 16)
		return;
	named[named_count++] = format;
	get_name = (const char *(*)(NSUInteger))dlsym(RTLD_DEFAULT, "MTLPixelFormatGetName");
	hm_print("pixel format %u is %s\n", format, get_name != NULL ? get_name(format) : "(no MTLPixelFormatGetName)");
}

/* the nil this device returns for a texture it cannot make, with the sentence that says why: Metal validates nothing before
 * this call (the base class has no -newTextureWithDescriptor: at all), so this line is the only account of the refusal */
static id
hm_refuse_texture(NSString *why)
{
	unsigned format = 0;
	const char *at = strstr([why UTF8String], "pixel format ");

	if (at != NULL && sscanf(at, "pixel format %u", &format) == 1 && format != 0)
		hm_name_format(format);
	hm_print("refused: a texture: %s\n", [why UTF8String]);
	return nil;
}

/*
 * Whether a texture is made compressed (UBWC, hakios_metal_texture_new_compressed): one the GPU only samples, which the
 * CPU fills through -replaceRegion: and reads through -getBytes: -- a 2D, one-level, single-sampled RGBA8 or BGRA8
 * texture of shared storage, used for ShaderRead alone, of 256x256 pixels or more. CoreAnimation's large
 * read-only textures are most of what its heavy frames read, and compressed they read in half the time (probe "UBWC").
 * Boot-arg metal_noubwc makes every texture linear as before.
 */
static BOOL
hm_compress_ok(void)
{
	static int off = -1;

	if (off < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		off = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_noubwc") != NULL;
	}
	return !off;
}

/*
 * ...and with boot-arg metal_ubwc_rt=1, CoreAnimation's offscreen render targets too: private, drawn into and sampled
 * (RenderTarget | ShaderRead, nothing else: no kernel stores into a compressed texture on this GPU, and a view in
 * another format than its sRGB pair would not read its bytes reinterpreted, the tiles holding every 8-bit format in one
 * order), of 65536 pixels or more -- the 832x1792, 896x1856 and 448x960 textures its
 * backdrop and blur passes draw and then read. An app-open frame is 31 passes, 17.8 ms on the GPU, eight of them over
 * the whole screen at 1-2.6 ms with 1 to 12 draws: some 18 MB a blended full-screen draw at ~14 GB/s, at the memory's
 * ceiling, and the same in GMEM. Compression is what moves fewer bytes. Private storage, because this processor never
 * reads such a texture (Metal forbids -getBytes: and -replaceRegion: on one; the core refuses both on a compressed render
 * target by name). On by default since the memory-bound heavy scenes (Settings, Control Center, Liquid Glass) of
 * logs/145651-run.log; boot-arg metal_ubwc_rt=0 turns it off, metal_noubwc turns every compressed texture off. The
 * fps report says how many were made.
 */
static unsigned hm_ubwc_rt_made, hm_ubwc_rt_linear, hm_ubwc_rt_reported;
/* textures made by layout: UBWC 8-bit, UBWC fp16, linear under 65536 pixels, linear mipped, linear non-2D, linear large 2D (the ones UBWC missed) */
static BOOL
hm_memoryless_load_dropped(void)
{
	static int on = -1;

	if (on < 0) on = !hm_boot_arg_set("metal_memoryless_gmem=0");
	return on;
}
/* boot-arg metal_memoryless=1: a MTLStorageModeMemoryless colour texture is made with no memory at all (hakios_metal_texture_new_memoryless). A
 * GMEM pass keeps it in its tiles and loads and stores nothing of it; a pass that must draw it in sysmem (tiled rendering off, fewer draws
 * than metal_gmem_draws, a draw the tiles cannot replay) binds it a pooled scratch buffer from the texture cache on first need. On by default
 * since 2026-12-15 (runs 163936, 171721, 191903: GPU time 22-25 s against 24-30, fps alike); metal_memoryless=0: real shared memory as before
 * (the kept pool below). metal_memoryless=2 is a bisect for the lock-screen clock: made lazily all the same, but drawn as real memory is (scratch
 * bound, what the tiles wrote stored). metal_mltrace=N: the first N closed passes with a memoryless attachment print one line each (tiles or
 * sysmem, draws, written/read/load/store masks, and per attachment whether its scratch held pixels before the pass). A texture the core refuses as memoryless (layered, 3D, mipped, multisample,
 * depth, compressed, written by a kernel) takes that old path too. The fps report's "memoryless" line says how many were made, how many
 * passes kept one in tiles alone, the bytes of tile loads and stores and of memory that saved, and the scratches made for fallbacks. */
static BOOL
hm_memoryless_real(void)
{
	static int on = -1;

	if (on < 0) {
		/* metal_glyphdump=N also turns memoryless off: the dump reads every attachment of the glyph chain back (memoryless was ruled
		 * out for the streaks, hc2-hc5), and the boot line has no room for metal_memoryless=0 beside the hero arguments */
		on = !hm_boot_arg_set("metal_memoryless=0") && !hm_boot_arg_set("metal_glyphdump=");
		if (hm_boot_arg_set("metal_mltrace=")) hakios_metal_memoryless_trace(hm_boot_arg_uint("metal_mltrace="));
	}
	return on;
}
static unsigned hm_memoryless_made_real, hm_memoryless_reported;
static unsigned hm_layouts_made[6], hm_layouts_reported[6];
/* the linear textures by why-not: storage, usage, format, size class (big/small), view bit, CPU-visible; the commonest printed with the layout line */
static struct hm_linear_kind { uint32_t key; unsigned count; unsigned w, h; } hm_linear_kinds[24];
static pthread_mutex_t hm_linear_lock = PTHREAD_MUTEX_INITIALIZER;
static void
hm_note_linear(MTLTextureDescriptor *d, MTLTextureUsage usage, BOOL memoryless)
{
	const uint32_t key = ((uint32_t)[d storageMode] & 7) | (((uint32_t)usage & 31) << 3) | (((uint32_t)[d pixelFormat] & 0x3ff) << 8) |
			     ((([d usage] & MTLTextureUsagePixelFormatView) != 0) << 18) | ((uint32_t)[d textureType] << 19) | ([d width] * [d height] >= 65536 ? 1u << 24 : 0) |
			     (memoryless ? 1u << 25 : 0) | ((uint32_t)[d mipmapLevelCount] > 1 ? 1u << 26 : 0);
	pthread_mutex_lock(&hm_linear_lock);
	for (unsigned i = 0; i < 24; i++) {
		if (hm_linear_kinds[i].count != 0 && hm_linear_kinds[i].key == key) { hm_linear_kinds[i].count++; pthread_mutex_unlock(&hm_linear_lock); return; }
	}
	for (unsigned i = 0; i < 24; i++) {
		if (hm_linear_kinds[i].count == 0) { hm_linear_kinds[i] = (struct hm_linear_kind){ key, 1, (unsigned)[d width], (unsigned)[d height] }; break; }
	}
	pthread_mutex_unlock(&hm_linear_lock);
}
static void
hm_report_linear(void)
{
	pthread_mutex_lock(&hm_linear_lock);
	for (unsigned n = 0; n < 8; n++) {
		unsigned best = 24;
		for (unsigned i = 0; i < 24; i++) if (hm_linear_kinds[i].count != 0 && (best == 24 || hm_linear_kinds[i].count > hm_linear_kinds[best].count)) best = i;
		if (best == 24) break;
		const uint32_t k = hm_linear_kinds[best].key;
		hm_print("fps: ... linear textures: %u x storage %u usage %#x format %u type %u%s%s%s%s, e.g. %ux%u\n", hm_linear_kinds[best].count, k & 7, (k >> 3) & 31,
			 (k >> 8) & 0x3ff, (k >> 19) & 31, (k >> 18) & 1 ? " +view" : "", (k >> 24) & 1 ? " large" : " small", (k >> 25) & 1 ? " memoryless" : "",
			 (k >> 26) & 1 ? " mipped" : "", hm_linear_kinds[best].w, hm_linear_kinds[best].h);
		hm_linear_kinds[best].count = 0;   /* (taken off the table: the next is the next commonest) */
	}
	memset(hm_linear_kinds, 0, sizeof(hm_linear_kinds));
	pthread_mutex_unlock(&hm_linear_lock);
}

static BOOL
hm_compress_rt_ok(void)
{
	static int on = -1;

	if (on < 0) {
		/* default on (the heavy scenes' blur passes are memory bound: logs/145651-run.log, 828x1792 passes of 2 draws at
		 * 8.6 to 20 ms on a GPU at 565 MHz); metal_ubwc_rt=0 turns it off again */
		on = !hm_boot_arg_set("metal_ubwc_rt=0");
	}
	return on;
}

/*
 * Boot-arg metal_rt8=1 (an experiment, default off): GPU-private intermediate render targets of RGBA16Float or RG16Float --
 * Liquid Glass's blur and backdrop passes -- are stored as RGBA8Unorm or RG8Unorm, half the bytes to draw and to sample.
 * The texture still answers the format asked (pixelFormat); the core, and so the tex descriptor, the RB's MRT format, the
 * clears, the blends and the GMEM bytes a pixel, all follow the 8-bit format the texture really is (every one reads
 * Texture::info(), none the pipeline's descriptor). The shader's output is converted by the RB, so values past 0..1 clamp and
 * gradients band: that is the price, and what the experiment measures. Not touched: Shared/Managed storage (the CPU reads
 * it), a texture with the PixelFormatView or ShaderWrite usage, anything but one 2D single-sample level, depth, R32Float,
 * IOSurface-backed ones (not this path). Returns the 8-bit format to store as, or 0 with *why naming the exclusion.
 */
static unsigned hm_rt8_stored[2], hm_rt8_excluded[5];
static const char *const hm_rt8_why[5] = { "shared/managed storage", "PixelFormatView usage", "ShaderWrite usage", "not one 2D single-sample level", "core refused" };
/* metal_rt8=1 as above. Two narrower variants, from the finding that 8-bit alone showed no gain (every target of 16 bits went, the
 * full-screen ones whose bandwidth was not the cost, and the bands showed): metal_rt8=2 only the MEMORYLESS RGBA16Float attachments
 * (never stored, so no banding is left in any texture; their cost is GMEM: 8 bytes a pixel of the tile instead of 4, i.e. twice the
 * bins -- 56 tiles in the main pass -- and the blur's blends read and write them), and metal_rt8=3 that and the private RGBA16Float
 * targets of at most HM_RT8_SMALL_PX pixels, the downsampled blur levels, whose 8 bits are re-blurred next and so band least.
 * Full-size private targets and RG16Float stay as they are in both. */
#define HM_RT8_SMALL_PX 700000u
static int
hm_rt8_mode(void)
{
	static int mode = -1;

	if (mode < 0) mode = hm_boot_arg_set("metal_rt8=1") ? 1 : hm_boot_arg_set("metal_rt8=2") ? 2 : hm_boot_arg_set("metal_rt8=3") ? 3 : 0;   /* off by default: with metal_rt8=2 + metal_glass_lod=4 (2026-11-27) Liquid Glass showed a black backdrop */
	return mode;
}
static BOOL
hm_rt8_on(void)
{
	return hm_rt8_mode() != 0;
}
static unsigned
hm_rt8_format(MTLTextureDescriptor *d, int *why)
{
	const MTLPixelFormat pf = [d pixelFormat];
	const MTLTextureUsage u = [d usage];

	*why = -1;
	if (!hm_rt8_on() || (pf != MTLPixelFormatRGBA16Float && pf != MTLPixelFormatRG16Float) || (u & MTLTextureUsageRenderTarget) == 0) return 0;
	if (hm_rt8_mode() >= 2) {
		const BOOL memoryless = [d storageMode] == MTLStorageModeMemoryless;
		const BOOL small = hm_rt8_mode() == 3 && (NSUInteger)[d width] * [d height] <= HM_RT8_SMALL_PX;

		if (pf != MTLPixelFormatRGBA16Float || !(memoryless || small)) return 0;
	}
	if ([d storageMode] != MTLStorageModePrivate && [d storageMode] != MTLStorageModeMemoryless) *why = 0;
	else if (u & MTLTextureUsagePixelFormatView) *why = 1;
	else if (u & MTLTextureUsageShaderWrite) *why = 2;
	else if ([d textureType] != MTLTextureType2D || [d mipmapLevelCount] != 1 || [d sampleCount] != 1) *why = 3;
	if (*why >= 0) return 0;
	return pf == MTLPixelFormatRGBA16Float ? (unsigned)MTLPixelFormatRGBA8Unorm : (unsigned)MTLPixelFormatRG8Unorm;
}

static BOOL
hm_compress(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)
{
	const MTLPixelFormat pf = [descriptor pixelFormat];
	/* (metal_ubwc_half=0: RGBA16F and RG16F render targets stay linear) */
	static int halfOn = -1;
	if (halfOn < 0) halfOn = !hm_boot_arg_set("metal_ubwc_half=0");
	const BOOL half = (pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatRG16Float) && halfOn;

	int rt8why;
	if (hm_rt8_format(descriptor, &rt8why) == MTLPixelFormatRG8Unorm) return NO;   /* (RG8 is laid out linear: the compressed layouts are RGBA8's) */
	if (!hm_compress_ok() || [descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||
	    (pf != MTLPixelFormatRGBA8Unorm && pf != MTLPixelFormatBGRA8Unorm && !half) ||
	    [descriptor width] * [descriptor height] < 65536) {
		return NO;
	}
	if (!half && usage == MTLTextureUsageShaderRead && [descriptor storageMode] == MTLStorageModeShared) {
		return YES;
	}
	/* (the descriptor's own usage for the view bit: the caller's USAGE has it dropped already) */
	return hm_compress_rt_ok() && usage == (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget) &&
	       ([descriptor usage] & MTLTextureUsagePixelFormatView) == 0 && [descriptor storageMode] == MTLStorageModePrivate;
}

/*
 * Memoryless textures' memory, kept for the next one. iOS 27's window server asks for its main pass's colour attachments
 * 1 and 2 (RGBA16F and the path renderer's R32F mask, 828x1792 here) memoryless, and anew for every frame: 17.5 MB a
 * frame from the kernel, zeroed and mapped for the GPU and given back, 40 buffers and 350 MB in 2 s at 10 frames a second
 * on the home screen at rest (fps: ... buffers, logs/102547-run.log). Nothing of a memoryless texture outlives its pass,
 * so the memory of one given up is as good as new for the next of the same shape: it is kept here (up to
 * HM_MEMORYLESS_KEEP bytes) and handed out again, uncleared, as Metal leaves a memoryless texture's contents undefined. A
 * command buffer still drawing into the old one is no hazard: the GPU takes passes one after the other off one ring, as
 * it does two passes into the same texture.
 */
#define HM_MEMORYLESS_KEEP      (48u << 20)
#define HM_MEMORYLESS_SLOTS     8

struct hm_memoryless {
	hakios_metal_texture *texture;  /* NULL: an empty slot */
	unsigned type, format, width, height, levels;
	MTLTextureUsage usage;
	uint64_t bytes, given;          /* its size, and when it was given up (a count): the oldest makes way */
};
static uint64_t hm_memoryless_gives;
static struct hm_memoryless hm_memoryless_kept[HM_MEMORYLESS_SLOTS];
static uint64_t hm_memoryless_bytes;
static pthread_mutex_t hm_memoryless_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	unsigned made, again;           /* for metal_fps: memoryless textures given new memory, and given kept memory */
	unsigned kept, freed;           /* ... and of those given up, the memory kept and the memory freed for want of room */
} hm_memoryless_stat;

static uint64_t
hm_memoryless_size(unsigned format, unsigned width, unsigned height, unsigned levels)
{
	unsigned bw = 1, bh = 1, bytes = 0;
	uint64_t total = 0;

	if (!hakios_metal_format_block(format, &bw, &bh, &bytes) || bytes == 0) return 0;
	for (unsigned l = 0; l < levels; l++) {
		const unsigned w = MAX(1u, width >> l), h = MAX(1u, height >> l);
		total += (uint64_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
	}
	return total;
}

/* a kept texture of this shape, the caller's now; NULL when there is none */
static hakios_metal_texture *
hm_memoryless_take(unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels, MTLTextureUsage usage)
{
	hakios_metal_texture *t = NULL;

	pthread_mutex_lock(&hm_memoryless_lock);
	for (unsigned i = 0; i < HM_MEMORYLESS_SLOTS; i++) {
		struct hm_memoryless *k = &hm_memoryless_kept[i];
		if (k->texture != NULL && k->type == type && k->format == format && k->width == width && k->height == height &&
		    k->levels == levels && k->usage == usage) {
			t = k->texture;
			hm_memoryless_bytes -= k->bytes;
			k->texture = NULL;
			break;
		}
	}
	if (t != NULL) hm_memoryless_stat.again++;
	else hm_memoryless_stat.made++;
	pthread_mutex_unlock(&hm_memoryless_lock);
	return t;
}

/* T, of that shape, kept for the next memoryless texture like it, the ones kept longest freed to make room (the lock
 * screen's shapes are not asked for again on the home screen, and kept they took the room of the home screen's) */
static void
hm_memoryless_give(hakios_metal_texture *t, unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels,
		   MTLTextureUsage usage)
{
	const uint64_t bytes = hm_memoryless_size(format, width, height, levels);
	hakios_metal_texture *out[HM_MEMORYLESS_SLOTS];
	unsigned outs = 0;

	pthread_mutex_lock(&hm_memoryless_lock);
	while (bytes != 0 && bytes <= HM_MEMORYLESS_KEEP) {
		struct hm_memoryless *free_slot = NULL, *oldest = NULL;
		for (unsigned i = 0; i < HM_MEMORYLESS_SLOTS; i++) {
			struct hm_memoryless *k = &hm_memoryless_kept[i];
			if (k->texture == NULL) {
				if (free_slot == NULL) free_slot = k;
			} else if (oldest == NULL || k->given < oldest->given) {
				oldest = k;
			}
		}
		if (free_slot != NULL && hm_memoryless_bytes + bytes <= HM_MEMORYLESS_KEEP) {
			*free_slot = (struct hm_memoryless){ t, type, format, width, height, levels, usage, bytes, ++hm_memoryless_gives };
			hm_memoryless_bytes += bytes;
			t = NULL;
			break;
		}
		if (oldest == NULL) break;
		out[outs++] = oldest->texture;
		hm_memoryless_bytes -= oldest->bytes;
		oldest->texture = NULL;
	}
	if (t != NULL) hm_memoryless_stat.freed++;
	else hm_memoryless_stat.kept++;
	pthread_mutex_unlock(&hm_memoryless_lock);
	if (t != NULL) hakios_metal_texture_free(t);
	for (unsigned i = 0; i < outs; i++) hakios_metal_texture_free(out[i]);
}

/*
 * The one gate a texture descriptor passes here, by hand. Metal's own validator (-[MTLTextureDescriptorInternal
 * validateWithDevice:]) is an assert that ends in abort(), like every validation context of this Metal, so it is never
 * called; and _MTLDevice has no -newTextureWithDescriptor: of its own to fall back on. What is served is what hakios-metal's
 * texture.hpp serves: one 2D level, one slice, one sample, shared memory, read and/or written by a kernel. The type, the
 * pixel format and the usage bits go to hakios_metal_texture_new as Metal's own numbers, so a format outside its table is
 * refused by the core with the format's name, and nothing here translates them a second time.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	hakios_metal_texture *texture;
	MTLTextureUsage usage;
	MTLTextureSwizzleChannels swizzle;

	if (hm_timeline_on() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, storage %lu, usage %#lx (not a surface)\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor storageMode],
			 (unsigned long)[descriptor usage]);
	}
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		return hm_refuse_texture([NSString stringWithFormat:@"the descriptor is %s, not an MTLTextureDescriptor",
							    descriptor != nil ? class_getName(object_getClass(descriptor)) : "nil"]);
	}
	if ([descriptor textureType] > MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"texture type %lu is past 3D (7): a multisample array or a texture buffer, "
							    "not served", (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor arrayLength] != 1 && [descriptor textureType] != MTLTextureType2DArray && [descriptor textureType] != MTLTextureType1DArray &&
	    [descriptor textureType] != MTLTextureTypeCubeArray) {
		return hm_refuse_texture([NSString stringWithFormat:@"an array of %lu slices; one slice is served",
							    (unsigned long)[descriptor arrayLength]]);
	}
	/* a multisample texture is a render target of 2 or 4 samples a pixel, resolved at the end of its pass (the core's
	 * hakios_metal_texture_new_multisample refuses another count or use by name) */
	if (([descriptor sampleCount] != 1) != ([descriptor textureType] == MTLTextureType2DMultisample)) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lu samples for texture type %lu; a count past 1 is a 2D multisample "
							    "texture's (4) alone", (unsigned long)[descriptor sampleCount], (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor depth] != 1 && [descriptor textureType] != MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"depth %lu for a 2D texture (it has depth 1)", (unsigned long)[descriptor depth]]);
	}
	if ([descriptor textureType] == MTLTextureType1D && [descriptor height] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"a 1D texture %lu high (it has height 1)", (unsigned long)[descriptor height]]);
	}
	if ([descriptor width] > 0xffffffffUL || [descriptor height] > 0xffffffffUL) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu does not fit the core's 32-bit sizes",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height]]);
	}
	usage = [descriptor usage];
	/* the right to make views of it later: the view that changes nothing is made, one that reinterprets the format is
	 * refused by name where it is asked for (-newTextureViewWithPixelFormat:...), so the bit is nothing to refuse here */
	usage &= ~(MTLTextureUsage)MTLTextureUsagePixelFormatView;
	/* 0x10000 and 0x20000: the two private hints a later Metal names after PixelFormatView in its usage strings,
	 * MTLTextureUsageNoConcurrentAccess and MTLTextureUsageBlockWritesOnly (iOS 27.2's shared cache). They promise the
	 * driver how a texture will be used, so that it may compress it or skip synchronisation; a texture here is linear
	 * and uncompressed, and there is nothing either promise changes. iOS 27's window server asks for 0x10005 (2470
	 * refusals in one boot while they were refused, and with them part of every frame). */
	if (usage & 0x30000) {
		HM_ONCE("a texture was asked for with usage %#lx: the private hints 0x10000 and 0x20000 change nothing for a linear "
			"uncompressed texture, and are dropped\n", (unsigned long)usage);
		usage &= ~(MTLTextureUsage)0x30000;
	}
	/* ShaderRead, ShaderWrite and RenderTarget (4) all go to hakios_metal_texture_new as Metal's bits: the layout is the
	 * same linear one for all three, and the usage decides what a dispatch (write) or a draw (render target) may do to
	 * the texture, each refused by name without its bit */
	if (usage & ~(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) {
		return hm_refuse_texture([NSString stringWithFormat:@"usage %#lx has bits this plug-in does not know", (unsigned long)usage]);
	}
	if (usage == MTLTextureUsageUnknown) {
		/* Metal's pre-iOS 9 default, which lets a texture be used every way; here that is read and written by a
		 * kernel and drawn into by a render pass */
		HM_ONCE("a texture was asked for with usage Unknown (0); it is given shader read, shader write and render target, the "
			"three uses one has here\n");
		usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
		if ([descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm ||
		    [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8) {
			usage = MTLTextureUsageRenderTarget;   /* a depth texture is tiled and is an attachment alone (hakios-metal's texture.hpp) */
		}
		{
			unsigned bw = 1, bh = 1, bytes = 0;

			if (hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) && (bw > 1 || bh > 1)) {
				usage = MTLTextureUsageShaderRead;   /* a compressed format is sampled alone */
			} else if ([descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureTypeCubeArray ||
				   [descriptor textureType] == MTLTextureType1DArray) {
				/* their faces and layers are drawn into and sampled; a kernel does not store into them here */
				usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
			}
		}
	}
	/* Memoryless is a render target an Apple GPU keeps in tile memory alone, its contents undefined past the pass. This GPU
	 * draws into memory (sysmem), so the texture is given memory like any other: what Metal leaves undefined is kept, which
	 * is one of the things undefined allows. CoreAnimation asks for these for its blur and backdrop passes, and a refusal
	 * here was a pass with no texture and a layer drawn from nothing. */
	if ([descriptor storageMode] == MTLStorageModeMemoryless) {
		HM_ONCE("a texture was asked for with memoryless storage; this GPU has no tile memory to keep it in, so it is given "
			"memory as any other texture is\n");
	}
	if ([descriptor storageMode] == MTLStorageModePrivate) {
		HM_ONCE("a texture was asked for with private storage; every texture here is shared memory, and that is what is "
			"given (the GPU reads the same pages the processor maps)\n");
	}
	if ([descriptor compressionType] != MTLTextureCompressionTypeLossless) {
		return hm_refuse_texture([NSString stringWithFormat:@"compression type %ld; this GPU's linear layout is not compressed "
							    "(lossless, 0, is what every texture here is)", (long)[descriptor compressionType]]);
	}
	swizzle = [descriptor swizzle];
	if (swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen || swizzle.blue != MTLTextureSwizzleBlue ||
	    swizzle.alpha != MTLTextureSwizzleAlpha) {
		return hm_refuse_texture([NSString stringWithFormat:@"a swizzle of (%u %u %u %u); only the identity (red 2, green 3, blue 4, "
							    "alpha 5) is served: the descriptor's own swizzle field carries the format's channel "
							    "order", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha]);
	}
	/* supports32BitFloatFiltering=1 (metal_caps_set): a 32-bit float texture a shader reads is filtered linearly by the TP
	 * whenever its sampler says Linear; nothing here lowers the filter. Said once per format so a phone log shows the path. */
	(void)hm_caps_active();
	if (hm_caps_value.value[hm_caps_sel_supports32BitFloatFiltering] == 1 && (usage & MTLTextureUsageShaderRead) &&
	    hakios_metal_format_is_float32((unsigned)[descriptor pixelFormat])) {
		static unsigned hm_fp32_said;
		unsigned bit = 1u << ((unsigned)[descriptor pixelFormat] == MTLPixelFormatR32Float ? 0 :
				      (unsigned)[descriptor pixelFormat] == MTLPixelFormatRG32Float ? 1 : 2);

		if (!(hm_fp32_said & bit)) {
			hm_fp32_said |= bit;
			hm_print("fp32filter: %s texture %lux%lu levels %lu read by shaders: linear filtering is the TP's (filterable %d)\n",
				 (bit == 1 ? "R32Float" : bit == 2 ? "RG32Float" : "RGBA32Float"), (unsigned long)[descriptor width],
				 (unsigned long)[descriptor height], (unsigned long)[descriptor mipmapLevelCount],
				 hakios_metal_format_linear_filterable((unsigned)[descriptor pixelFormat]));
		}
	}
	/* (a memoryless texture of one 1D or 2D slice: its memory from hm_memoryless_take, and back there at its dealloc) */
	const BOOL memoryless = [descriptor storageMode] == MTLStorageModeMemoryless && !hm_compress(descriptor, usage) &&
				([descriptor textureType] == MTLTextureType2D || [descriptor textureType] == MTLTextureType1D);
	int rt8why;
	unsigned rt8 = hm_rt8_format(descriptor, &rt8why);   /* metal_rt8=1: the 8-bit format the core is given, or 0 */
	unsigned coreFormat = rt8 != 0 ? rt8 : (unsigned)[descriptor pixelFormat];
	unsigned shape[5] = { (unsigned)[descriptor textureType], coreFormat, (unsigned)[descriptor width],
				    (unsigned)[descriptor height], (unsigned)[descriptor mipmapLevelCount] };
	/* the mip levels are the core's (texture.hpp: fdl6_layout's rule, which the TP follows): it refuses a count past the
	 * bottom of the chain with the numbers */
	if ([descriptor textureType] == MTLTextureType2DMultisample) {
		/* drawn into and resolved, never read or written by a shader here: the shader bits Metal's Unknown default
		 * gives are dropped rather than refused */
		texture = hakios_metal_texture_new_multisample(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							       (unsigned)[descriptor height], (unsigned)[descriptor sampleCount],
							       (unsigned)(usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite));
	} else if ([descriptor textureType] == MTLTextureType1DArray || [descriptor textureType] == MTLTextureTypeCubeArray ||
		   [descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureType2DArray) {
		/* the layered types, with their mip levels (each layer the chain of them). A cube's and a cube array's slices
		 * are its faces, six a cube, as Metal's slice numbering has them; a 1D array is one row high */
		const MTLTextureType type = [descriptor textureType];
		const BOOL faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
		const NSUInteger layers = type == MTLTextureTypeCube ? 6 : [descriptor arrayLength] * (faces ? 6 : 1);
		texture = hakios_metal_texture_new_layered(_gpu, (unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							   faces ? (unsigned)[descriptor width] : type == MTLTextureType1DArray ? 1 : (unsigned)[descriptor height],
							   (unsigned)layers, (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
	} else if ([descriptor textureType] == MTLTextureType3D) {
		texture = hakios_metal_texture_new_3d(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width], (unsigned)[descriptor height],
						      (unsigned)[descriptor depth], (unsigned)usage);
	} else if (hm_compress(descriptor, usage) &&
		   /* (a descriptor a kernel was found to address as an image, which a compressed texture costs a linear twin and two
		    * copies a dispatch for: linear from then on, CoreAnimation re-creating the same backdrop textures every frame) */
		   hakios_metal_device_image_signature(_gpu, coreFormat, (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage) == 0) {
		texture = hakios_metal_texture_new_compressed(_gpu, coreFormat, (unsigned)[descriptor width],
							      (unsigned)[descriptor height], (unsigned)usage);
		if (usage != MTLTextureUsageShaderRead) {
			__atomic_add_fetch(texture != NULL ? &hm_ubwc_rt_made : &hm_ubwc_rt_linear, 1, __ATOMIC_RELAXED);
		}
		if (hm_timeline_on()) {
			hm_print("timeline: a compressed texture of %lux%lu, format %lu, usage %#lx: %s\n", (unsigned long)[descriptor width],
				 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)usage,
				 texture != NULL ? "made" : hakios_metal_error());
		}
		/* (a layout the core does not give -- a build without Mesa's, a size it has none for -- is a linear texture, as
		 * before compression: the same pixels, more bytes) */
		if (texture == NULL) {
			HM_ONCE("a compressed %lux%lu texture was not made (%s): one that is not is made linear instead\n", (unsigned long)[descriptor width],
				(unsigned long)[descriptor height], hakios_metal_error());
			texture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], coreFormat,
								  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		}
	} else {
		texture = NULL;
		if (memoryless && hm_memoryless_real() && [descriptor textureType] == MTLTextureType2D && [descriptor mipmapLevelCount] == 1 &&
		    [descriptor sampleCount] == 1 && (usage & MTLTextureUsageRenderTarget) != 0 && (usage & MTLTextureUsageShaderWrite) == 0) {
			texture = hakios_metal_texture_new_memoryless(_gpu, coreFormat, (unsigned)[descriptor width], (unsigned)[descriptor height],
								      (unsigned)usage);
			if (texture != NULL) {
				__atomic_add_fetch(&hm_memoryless_made_real, 1, __ATOMIC_RELAXED);
				HM_ONCE("metal_memoryless=1: a %lux%lu memoryless texture (format %lu) made with no memory: kept in GMEM, a scratch bound only if a pass draws it in sysmem\n",
					(unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat]);
			} else {
				HM_ONCE("metal_memoryless=1: a memoryless texture was refused as one without memory (%s): made with memory as before\n", hakios_metal_error());
			}
		}
		if (texture == NULL && memoryless) {
			texture = hm_memoryless_take(shape[0], shape[1], shape[2], shape[3], shape[4], usage);
		}
		if (texture == NULL) {
			texture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], coreFormat,
								  (unsigned)[descriptor width], (unsigned)[descriptor height],
								  (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
		}
	}
	if (texture == NULL && rt8 != 0) {
		/* (the 8-bit store was not made: the texture is as asked, 16-bit, and counted as excluded) */
		__atomic_add_fetch(&hm_rt8_excluded[4], 1, __ATOMIC_RELAXED);
		HM_ONCE("metal_rt8: an 8-bit %lux%lu texture was not made (%s): made in its own 16-bit format instead\n", (unsigned long)[descriptor width],
			(unsigned long)[descriptor height], hakios_metal_error());
		texture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		rt8 = 0;
		rt8why = -1;
		shape[1] = (unsigned)[descriptor pixelFormat];
	}
	if (texture == NULL) {
		/* the core's own sentence: the format by name, a size outside 1..32767, or no memory */
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu, pixel format %lu, usage %#lx: %s", (unsigned long)[descriptor width],
							    (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
							    (unsigned long)usage, hakios_metal_error()]);
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
	if (memoryless && made != nil && !hakios_metal_texture_is_memoryless(texture)) [made hakiosKeepMemoryAs:shape];
	if (made != nil && rt8 != 0) {
		[made hakiosSetReportedFormat:[descriptor pixelFormat]];
		__atomic_add_fetch(&hm_rt8_stored[rt8 == MTLPixelFormatRGBA8Unorm ? 0 : 1], 1, __ATOMIC_RELAXED);
	} else if (rt8why >= 0) {
		__atomic_add_fetch(&hm_rt8_excluded[rt8why], 1, __ATOMIC_RELAXED);
	}
	{
		/* the layouts made, for the fps report: UBWC (the 8-bit formats / the 16-bit float ones), and linear ones by size and by why */
		const BOOL big = [descriptor width] * [descriptor height] >= 65536;
		const BOOL fp16 = [descriptor pixelFormat] == MTLPixelFormatRGBA16Float || [descriptor pixelFormat] == MTLPixelFormatRG16Float;
		const unsigned k = hakios_metal_texture_is_compressed(texture) ? (fp16 ? 1 : 0) : !big ? 2 : [descriptor mipmapLevelCount] > 1 ? 3 :
				   [descriptor textureType] != MTLTextureType2D ? 4 : 5;
		__atomic_add_fetch(&hm_layouts_made[k], 1, __ATOMIC_RELAXED);
		if (k >= 2) hm_note_linear(descriptor, usage, memoryless);
	}
	return made;
}

/*
 * A surface asked for as 'l10r' (ARGB2101010LE) is made BGRA by the kernel (MiniIOSurface.cpp, :821) and marked with what
 * was asked (HakiosAskedPixelFormat). Its maker, SpringBoard's SDF pipelines, was built for BGR10A2 (format 94), so a
 * BGRA8 view reads the ten-bit words as four bytes: the streaks of heroclock/PACKED-SDF.md. A BGRA8 view of such a
 * surface is therefore made as BGR10A2 over the same bytes (both four bytes a pixel). Risk, not guarded: a surface asked
 * for as 'l10r' but drawn by CoreAnimation's software renderer as real BGRA8 would read wrong; the kernel does not record
 * the format it was drawn at. The texture answers the format asked (hakiosSetReportedFormat), and a BGRA8 or BGRA8_sRGB
 * view of it is BGR10A2 as well (-hakiosViewWithPixelFormat:). A copy from it into a texture that really is BGRA8 is
 * converted by the 2D engine, not copied as bytes. Boot-arg surf_l10r=0: not done (as before).
 */
static unsigned
hm_l10r_format(IOSurfaceRef surface, NSUInteger plane, NSUInteger format)
{
	static int l10r_view = -1;
	CFTypeRef asked;
	uint32_t four = 0;

	if ((format != MTLPixelFormatBGRA8Unorm && format != MTLPixelFormatBGRA8Unorm_sRGB) || plane != 0 || surface == NULL) {
		return (unsigned)format;
	}
	if (l10r_view < 0) {
		l10r_view = hm_boot_arg_set("surf_l10r=0") ? 0 : 1;
	}
	if (!l10r_view) {
		return (unsigned)format;
	}
	asked = IOSurfaceCopyValue(surface, CFSTR("HakiosAskedPixelFormat"));
	if (asked != NULL && CFGetTypeID(asked) == CFNumberGetTypeID()) {
		CFNumberGetValue((CFNumberRef)asked, kCFNumberSInt32Type, &four);
	}
	if (asked != NULL) {
		CFRelease(asked);
	}
	if (four != 'l10r') {
		return (unsigned)format;
	}
	HM_ONCE("surf: l10r surfaces read as BGR10A2 (surf_l10r=0 undoes)\n");
	return (unsigned)MTLPixelFormatBGR10A2Unorm;
}

/* An IOSurface is the window server's memory, and what CAMetalLayer makes its drawables of: the texture is the
 * surface's own pixels (hakios-metal asks the kernel for the surface's memory as a GPU buffer), so drawing into it is
 * drawing into what the compositor reads. A refusal here is LOUD and named, never a quiet nil: the earlier plug-in's
 * nil became a drawable with a nil texture that CoreAnimation asserted on somewhere else. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (hm_timeline_on() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, usage %#lx, over surface %u\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage],
			 surface != NULL ? IOSurfaceGetID(surface) : 0);
	}
	MTLTextureUsage usage;
	hakios_metal_texture *texture;
	HakiosMetalTexture *t;

	/* The kernel hands the surface's memory to the GPU by its ID (hakios-metal: Texture::wrapSurface), so the texture's
	 * rows are the surface's: what the display or another process reads is what is drawn. Only the descriptor's shape is
	 * checked here; the rows, the FourCC against the format and the size are hakios-metal's to judge, by name. */
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]] || surface == NULL) {
		return hm_refuse_texture(@"an IOSurface texture needs an MTLTextureDescriptor and a surface");
	}
	if ([descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||
	    [descriptor arrayLength] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"an IOSurface texture of type %lu, %lu levels, %lu samples, %lu slices: a "
							    "single-level 2D texture is what a surface takes", (unsigned long)[descriptor textureType],
							    (unsigned long)[descriptor mipmapLevelCount], (unsigned long)[descriptor sampleCount],
							    (unsigned long)[descriptor arrayLength]]);
	}
	usage = [descriptor usage];
	if (usage == MTLTextureUsageUnknown) {
		/* Unknown is "any use": read, written by a kernel and drawn into, as -newTextureWithDescriptor: gives it */
		usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	}
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	/*
	 * A framebuffer with a rotation (MTLTextureDescriptor's private -rotation, 1 to 3 quarter turns): backboardd makes
	 * one when an application turns the screen, a 2436 x 1125 texture over the 1125 x 2436 display surface, and draws
	 * it landscape whatever the device answers for render target rotation. The RB writes rows as they lie, so it draws
	 * into a texture of its own of the descriptor's size, kept with the surface's texture so that a pass loading the
	 * last frame finds it there, and the 2D engine lays it into the surface turned (-hakiosTurnInto:, at the command
	 * buffer's commit).
	 */
	{
		const NSUInteger rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;

		if (rotation >= 1 && rotation <= 3 && IOSurfaceGetPlaneCount(surface) <= 1 && plane == 0) {
			const BOOL quarter = rotation != 2;
			const size_t sw = IOSurfaceGetWidth(surface), sh = IOSurfaceGetHeight(surface);

			if (quarter ? ([descriptor width] == sh && [descriptor height] == sw) : ([descriptor width] == sw && [descriptor height] == sh)) {
				hakios_metal_texture *upright = hakios_metal_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), 0, (unsigned)[descriptor pixelFormat],
												   (unsigned)sw, (unsigned)sh,
												   (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget));
				hakios_metal_texture *drawn = upright == NULL ? NULL :
							      hakios_metal_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
											      (unsigned)[descriptor height], 1,
											      (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget));

				if (drawn != NULL) {
					HM_ONCE("a framebuffer turned by rotation %lu over IOSurface %u (%zux%zu) is drawn %lux%lu and turned into the "
						"surface by the 2D engine at each commit\n", (unsigned long)rotation, IOSurfaceGetID(surface), sw, sh,
						(unsigned long)[descriptor width], (unsigned long)[descriptor height]);
					t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:drawn descriptor:descriptor
										       usage:MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget];
					[t hakiosSetIOSurface:surface plane:0];
					/* Metal's rotation n is the 2D engine's a6xx_rotation n (a guess the display settles: see the
					 * screenshots of a turned screen) */
					[t hakiosSetTurned:upright rotation:(unsigned)rotation];
					return t;
				}
				if (upright != NULL) {
					hakios_metal_texture_free(upright);
				}
			}
		}
	}
	/* the format the core is given: the descriptor's, or BGR10A2 for a BGRA8 view of an 'l10r' surface (hm_l10r_format; one
	 * look at the surface's values, not one per attempt below) */
	const unsigned viewFormat = hm_l10r_format(surface, plane, [descriptor pixelFormat]);

	if (([descriptor pixelFormat] == 500 || [descriptor pixelFormat] == 540) && IOSurfaceGetPlaneCount(surface) == 2 && plane == 0) {
		/* the private two-plane formats a decoded picture is sampled through, read and never drawn into: 500,
		 * CoreAnimation's for a photo, sampled as RGB; and 540 (MTLPixelFormatRGB8_420_2P by the descriptor's own
		 * description), VideoToolbox's for the live wallpaper's 512x512 '420f' frames, sampled as the planes'
		 * own values (-hakiosConvertYCbCr) */
		/* as an RGBA8 copy converted from the planes (-hakiosShadowYCbCr:): the texture unit here does not convert
		 * as Apple's does */
		/* (compressed where it is large enough, as hm_compress decides for a texture of its own: the copy is sampled
		 * and only ever written through replace, and SpringBoard's heavy frames read a 1105x1160 one most after the
		 * wallpaper) */
		hakios_metal_texture *copy = NULL;
		if (hm_compress_ok() && [descriptor width] * [descriptor height] >= 65536) {
			copy = hakios_metal_texture_new_compressed(_gpu, 70, (unsigned)[descriptor width], (unsigned)[descriptor height],
								   (unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			copy = hakios_metal_texture_new_levels(_gpu, 2, 70, (unsigned)[descriptor width], (unsigned)[descriptor height], 1,
								(unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"a %lux%lu RGBA8 copy of a two-plane surface: %s",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height], hakios_metal_error()]);
		}
		HM_ONCE("a two-plane YCbCr surface sampled as format %lu is read through an RGBA8 copy converted from it, made again "
			"when the surface changes\n", (unsigned long)[descriptor pixelFormat]);
		t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:MTLTextureUsageShaderRead];
		[t hakiosShadowYCbCr:surface format:[descriptor pixelFormat]];
		return t;
	} else {
		/* A surface is drawn into whatever usage its texture was asked with: CoreAnimation renders a material's
		 * snapshot (the App Library's blurred wallpaper) into a texture it made with ShaderRead alone, and Apple's
		 * driver does not hold it to the usage. A surface's rows are linear, so a render target costs nothing here;
		 * one is added wherever the core takes it for the format, and the usage asked for is the fallback. */
		texture = NULL;
		if ((usage & MTLTextureUsageRenderTarget) == 0) {
			texture = hakios_metal_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), (unsigned)plane, viewFormat,
								     (unsigned)[descriptor width], (unsigned)[descriptor height],
								     (unsigned)(usage | MTLTextureUsageRenderTarget));
			if (texture != NULL) {
				usage |= MTLTextureUsageRenderTarget;
			}
		}
		if (texture == NULL) {
			texture = hakios_metal_texture_new_iosurface(_gpu, IOSurfaceGetID(surface), (unsigned)plane, viewFormat,
								     (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage);
		}
	}
	if (texture == NULL && IOSurfaceGetPlaneCount(surface) <= 1 && IOSurfaceGetBytesPerRow(surface) % 64 != 0 &&
	    ([descriptor usage] == MTLTextureUsageUnknown ||
	     ([descriptor usage] & ~MTLTextureUsagePixelFormatView & ~MTLTextureUsageShaderRead & ~MTLTextureUsageRenderTarget &
	      ~MTLTextureUsageShaderWrite) == 0) &&
	    plane == 0) {
		/* rows the GPU cannot take where they lie: a copy of them (-hakiosShadow:), made again when the surface
		 * changes. Whatever writes the copy -- a kernel, or a pass drawing into it, which backboardd does with the
		 * App Library's snapshot (4512-byte rows) whatever usage it asked for -- goes back into the surface when its
		 * command buffer completes (-hakiosWriteBackShadow); a render target is given wherever the format takes one,
		 * as over an aligned surface above */
		/* (the usage the client asked for, reported as it is: the core serves a kernel's store through any linear texture
		 * whatever its usage -- CoreAnimation's blur kernels write textures it made ShaderRead|RenderTarget -- and a store
		 * into this copy reaches the surface because the dispatch writes back a copy its kernel writes, whatever the bit,
		 * on the kernel's own word that it stores there: -hakiosKernelWritesShadow) */
		const MTLTextureUsage writes = [descriptor usage] & MTLTextureUsageShaderWrite;
		MTLTextureUsage copyUsage = MTLTextureUsageShaderRead | writes | MTLTextureUsageRenderTarget;
		hakios_metal_texture *copy = hakios_metal_texture_new_levels(_gpu, 2, viewFormat, (unsigned)[descriptor width],
									     (unsigned)[descriptor height], 1, (unsigned)copyUsage);

		if (copy == NULL) {
			copyUsage = MTLTextureUsageShaderRead | writes;
			copy = hakios_metal_texture_new_levels(_gpu, 2, viewFormat, (unsigned)[descriptor width],
							       (unsigned)[descriptor height], 1, (unsigned)copyUsage);
		}
		if (copy != NULL) {
			HM_ONCE("a texture over an IOSurface of rows the GPU cannot take (%zu bytes) is a copy of them, made again when the "
				"surface changes\n", IOSurfaceGetBytesPerRow(surface));
			t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:copyUsage];
			if (viewFormat != (unsigned)[descriptor pixelFormat]) [t hakiosSetReportedFormat:[descriptor pixelFormat]];
			[t hakiosShadow:surface];
			return t;
		}
	}
	if (texture == NULL) {
		/* what the surface is, beside the core's sentence: a format the core does not take is most often a layout of
		 * the surface's (a FourCC and its planes) that it has not been taught, and these are what teach it */
		OSType fourcc = IOSurfaceGetPixelFormat(surface);
		size_t planes = IOSurfaceGetPlaneCount(surface);
		char shape[160];

		snprintf(shape, sizeof(shape), "'%c%c%c%c', %zux%zu, %zu rows of %zu bytes, %zu plane(s)", (char)(fourcc >> 24), (char)(fourcc >> 16),
			 (char)(fourcc >> 8), (char)fourcc, IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetHeight(surface),
			 IOSurfaceGetBytesPerRow(surface), planes);
		if (planes > 1) {
			size_t l = strlen(shape);

			snprintf(shape + l, sizeof(shape) - l, "; plane 1 %zux%zu, rows of %zu bytes", IOSurfaceGetWidthOfPlane(surface, 1),
				 IOSurfaceGetHeightOfPlane(surface, 1), IOSurfaceGetBytesPerRowOfPlane(surface, 1));
		}
		/* and the pixel format by Metal's own name for it: the private ones (500 and up) are numbered nowhere public,
		 * and the descriptor's description is the one place the system names them */
		NSString *named = @"";
		for (NSString *line in [[descriptor description] componentsSeparatedByString:@"\n"]) {
			if ([line rangeOfString:@"pixelFormat"].location != NSNotFound) {
				named = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
				break;
			}
		}
		const unsigned long rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						   ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;
		return hm_refuse_texture([NSString stringWithFormat:@"over IOSurface %u (%s), plane %lu, usage %#lx, %@, rotation %lu: %s",
								    IOSurfaceGetID(surface), shape, (unsigned long)plane, (unsigned long)[descriptor usage], named,
								    rotation, hakios_metal_error()]);
	}
	/*
	 * A ten-bit view (RGB10A2Unorm, BGR10A2Unorm) of a surface asked for as 'w30r', which the kernel made BGRA and marked
	 * (MiniIOSurface.cpp, HakiosAskedPixelFormat): the pixels are what the surface's maker wrote, ten bits a colour and
	 * two bits of padding, and VideoToolbox reads them so -- the padding as alpha, zero, and its pictures came out
	 * transparent. On Apple's GPU the surface keeps its FourCC and its driver reads no alpha in it; here the view reads
	 * alpha as one (a swizzle, which reads alone see: what is drawn into the surface is drawn as it is).
	 * Boot-arg surf_w30r=0: not done (as before).
	 */
	if (([descriptor pixelFormat] == MTLPixelFormatRGB10A2Unorm || [descriptor pixelFormat] == MTLPixelFormatBGR10A2Unorm) && plane == 0) {
		static int w30r_opaque = -1;

		if (w30r_opaque < 0) {
			w30r_opaque = hm_boot_arg_set("surf_w30r=0") ? 0 : 1;
		}
		CFTypeRef asked = w30r_opaque ? IOSurfaceCopyValue(surface, CFSTR("HakiosAskedPixelFormat")) : NULL;
		uint32_t four = 0;

		if (asked != NULL && CFGetTypeID(asked) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)asked, kCFNumberSInt32Type, &four);
		}
		if (asked != NULL) {
			CFRelease(asked);
		}
		if (four == 'w30r' || four == 'w30R') {
			hakios_metal_texture *opaque = hakios_metal_texture_new_swizzled(texture, MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
											  MTLTextureSwizzleBlue, MTLTextureSwizzleOne);

			if (opaque != NULL) {
				HM_ONCE("a ten-bit view of a surface asked for as '%c%c%c%c' reads alpha as one: its two top bits are padding\n",
					(char)(four >> 24), (char)(four >> 16), (char)(four >> 8), (char)four);
				hakios_metal_texture_free(texture);
				texture = opaque;
			}
		}
	}
	t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
	/* (an 'l10r' surface's texture answers the format asked, as Metal's does: CoreAnimation's own choices stay as they were) */
	if (viewFormat != (unsigned)[descriptor pixelFormat]) [t hakiosSetReportedFormat:[descriptor pixelFormat]];
	[t hakiosSetIOSurface:surface plane:plane];
	return t;
}

/* The other resource kinds, each refused by name: the base class answers these with nil-stubs that say nothing. */

/* --- samplers --- */

static id
hm_refuse_sampler(NSString *why)
{
	hm_print("refused: a sampler state: %s\n", [why UTF8String]);
	return nil;
}

/*
 * The descriptor's fields, checked against the ranges -[_MTLSamplerState initWithDevice:samplerDescriptor:] asserts on
 * (see its declaration above), BEFORE the sampler is made and before super is called: an invalid value handed to super
 * kills the process, and this method is the only gate in front of it (_MTLDevice has no -newSamplerStateWithDescriptor:
 * of its own). Then the fields go to hakios_metal_sampler_new in Metal's own numbering (MTLSampler.h, MTLDepthStencil.h),
 * and what the core does not serve -- a value outside Metal's enums, or ClampToZero beside a coloured border on one
 * sampler (its one BCOLOR) -- comes back as NULL with the core's sentence, which is printed and turned into nil. Only a
 * descriptor that passed both is given to super.
 */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	struct hakios_metal_sampler_desc desc;
	hakios_metal_sampler *sampler;

	if (descriptor == nil || ![descriptor isKindOfClass:[MTLSamplerDescriptor class]]) {
		return hm_refuse_sampler([NSString stringWithFormat:@"the descriptor is %s, not an MTLSamplerDescriptor (Metal's own init would abort on it)",
							    descriptor != nil ? class_getName(object_getClass(descriptor)) : "nil"]);
	}
	memset(&desc, 0, sizeof(desc));
	desc.min_filter = (unsigned)[descriptor minFilter];
	desc.mag_filter = (unsigned)[descriptor magFilter];
	desc.mip_filter = (unsigned)[descriptor mipFilter];
	desc.s_address = (unsigned)[descriptor sAddressMode];
	desc.t_address = (unsigned)[descriptor tAddressMode];
	desc.r_address = (unsigned)[descriptor rAddressMode];
	desc.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0;
	desc.lod_min_clamp = [descriptor lodMinClamp];
	desc.lod_max_clamp = [descriptor lodMaxClamp];
	desc.max_anisotropy = (unsigned)[descriptor maxAnisotropy];
	desc.compare_function = (unsigned)[descriptor compareFunction];
	desc.border_color = (unsigned)[descriptor borderColor];
	if (desc.min_filter >= 3 || desc.mag_filter >= 3) {
		return hm_refuse_sampler([NSString stringWithFormat:@"min filter %u, mag filter %u: MTLSamplerMinMagFilter is Nearest 0 or "
							    "Linear 1 (Metal's own init asserts on anything from 3 up)", desc.min_filter, desc.mag_filter]);
	}
	if (desc.mip_filter >= 3) {
		return hm_refuse_sampler([NSString stringWithFormat:@"mip filter %u: MTLSamplerMipFilter is 0, 1 or 2", desc.mip_filter]);
	}
	if (desc.s_address >= 7 || desc.t_address >= 7 || desc.r_address >= 7) {
		return hm_refuse_sampler([NSString stringWithFormat:@"address modes %u %u %u: MTLSamplerAddressMode is 0 to 5 (Metal's own init "
							    "asserts from 7 up)", desc.s_address, desc.t_address, desc.r_address]);
	}
	if (desc.border_color >= 4) {
		return hm_refuse_sampler([NSString stringWithFormat:@"border colour %u: MTLSamplerBorderColor is 0, 1 or 2", desc.border_color]);
	}
	if (desc.compare_function > 7) {
		return hm_refuse_sampler([NSString stringWithFormat:@"compare function %u: MTLCompareFunction is Never 0 to Always 7", desc.compare_function]);
	}
	if ([descriptor supportArgumentBuffers]) {
		HM_ONCE("a sampler was asked for with supportArgumentBuffers; this plug-in has no argument buffers, and the sampler is "
			"made for the encoder's -setSamplerState: alone\n");
	}
	(void)hm_caps_active();
	if (hm_caps_value.value[hm_caps_sel_supports32BitFloatFiltering] == 1 && (desc.min_filter == 1 || desc.mag_filter == 1 || desc.mip_filter == 2)) {
		HM_ONCE("fp32filter: a linear sampler (min %u mag %u mip %u, anisotropy %u) is encoded as asked, whatever texture it meets "
			"(supports32BitFloatFiltering answers YES)\n", desc.min_filter, desc.mag_filter, desc.mip_filter, desc.max_anisotropy);
	}
	sampler = hakios_metal_sampler_new(_gpu, &desc);
	if (sampler == NULL) {
		/* the core's sentence names the mode it does not serve */
		return hm_refuse_sampler([NSString stringWithFormat:@"filters %u/%u/%u, address modes %u/%u/%u, border %u, compare %u, "
							    "anisotropy %u: %s", desc.min_filter, desc.mag_filter, desc.mip_filter, desc.s_address,
							    desc.t_address, desc.r_address, desc.border_color, desc.compare_function,
							    desc.max_anisotropy, hakios_metal_error()]);
	}
	return [[HakiosMetalSamplerState alloc] initWithHakiosDevice:self sampler:sampler descriptor:descriptor];
}

/* Both halves of a depth/stencil state are served (hakios-metal's DepthState and StencilState): the faces are read into
 * the state once and each draw that binds it carries them. */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLDepthStencilDescriptor class]]) {
		hm_refusal(self, _cmd, "was given no MTLDepthStencilDescriptor; it returns nil");
		return nil;
	}
	return [[HakiosMetalDepthStencilState alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

/* MTLArgumentDescriptor members, in the layout the front end reads back (HakiosMetalArgumentEncoder) */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	return [[HakiosMetalArgumentEncoder alloc] initWithDevice:self arguments:arguments];
}

/* What a heap has to hold a texture or a buffer made from it: the core's plan of the texture, the same one creation
 * allocates by, so a heap sized from these (MPS sizes its temporary-texture heaps so) has room for what it is then asked
 * to make; HakiosMetalHeap counts each resource's allocatedSize, which is the same number. 4 KiB alignment: every
 * layout here starts on a page. */
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	MTLTextureUsage usage = [descriptor usage] & ~(MTLTextureUsage)MTLTextureUsagePixelFormatView;
	const MTLTextureType type = [descriptor textureType];
	const BOOL depth = [descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm ||
			   [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8;
	const unsigned layers = type == MTLTextureType2DArray || type == MTLTextureType1DArray ? (unsigned)[descriptor arrayLength] :
				type == MTLTextureTypeCubeArray ? (unsigned)[descriptor arrayLength] * 6 : type == MTLTextureTypeCube ? 6 :
				type == MTLTextureType3D ? (unsigned)[descriptor depth] : 1;
	uint64_t bytes = 0;

	/* (the usage only decides what the plan accepts, not its bytes: Unknown is resolved as creation resolves it) */
	if (usage == MTLTextureUsageUnknown) {
		usage = depth || type == MTLTextureType2DMultisample ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
	}
	if (type == MTLTextureType2DMultisample) {
		usage &= ~(MTLTextureUsage)MTLTextureUsageShaderWrite;
	}
	if (hakios_metal_texture_plan_bytes((unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
					    (unsigned)[descriptor height], layers, (unsigned)[descriptor mipmapLevelCount],
					    (unsigned)[descriptor sampleCount], (unsigned)usage, &bytes) != 0) {
		hm_name_format((unsigned)descriptor.pixelFormat);
		hm_print("refused: -heapTextureSizeAndAlignWithDescriptor: of %lux%lu, pixel format %lu, type %lu: %s; it answers 0 bytes\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)type, hakios_metal_error());
		return (MTLSizeAndAlign){ 0, 4096 };
	}
	return (MTLSizeAndAlign){ (NSUInteger)bytes, 4096 };
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	(void)options;
	return (MTLSizeAndAlign){ length, 256 };   /* a buffer's allocatedSize is its length */
}

- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	if (descriptor == nil) {
		hm_print("refused: a heap without a descriptor; it returns nil\n");
		return nil;
	}
	return [[HakiosMetalHeap alloc] initWithDevice:self descriptor:descriptor];      /* (placement too: see HakiosMetalHeap) */
}

/* A resource group is a residency set of Apple's GPU drivers: what it names is made resident together through the
 * command buffer that is handed it. Every allocation here is resident for as long as it exists, so a group would say
 * nothing; and its protocol (MTLResourceGroupSPI) is the GPU bundle's, not in this process. nil is the answer callers
 * already take as "no group": AppleCVAPhoto in mediaserverd tests it before each use and skips the call. */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return nil;
}

- (id)newFence
{
	return [[HakiosMetalFence alloc] initWithDevice:(id<MTLDevice>)self];
}

- (id)newEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}

- (id)newSharedEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}

@end

/* ============================================================================================================
 * The buffer: hakios-metal's GPU memory with its CPU mapping
 * ============================================================================================================ */

@implementation HakiosMetalBuffer

/* Conformance is a static property of the class and callers test it (MPS tests the command buffer's before anything
 * else); it is declared for the one protocol this class does answer. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLBuffer), "MTLBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device length:(NSUInteger)length
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_buffer = hakios_metal_buffer_new([device hakiosDevice], length);
	if (_buffer == NULL) {
		hm_print("refused: a buffer of %lu bytes: %s\n", (unsigned long)length, hakios_metal_error());
		[self release];
		return nil;
	}
	_device = [device retain];
	return self;
}

- (void)dealloc
{
	if (_buffer != NULL) {
		hakios_metal_buffer_free(_buffer);   /* a command buffer still using it keeps its own reference */
	}
	if (_deallocator != nil) {
		_deallocator(_callerBytes, _callerLength);
		[_deallocator release];
	}
	[_device release];
	[super dealloc];
}

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = [deallocator copy];
	_callerBytes = bytes;
	_callerLength = length;
}

- (hakios_metal_buffer *)hakiosBuffer { return _buffer; }

- (void *)contents          { return hakios_metal_buffer_contents(_buffer); }
- (NSUInteger)length        { return (NSUInteger)hakios_metal_buffer_length(_buffer); }
- (uint64_t)gpuAddress      { return hakios_metal_buffer_gpu_address(_buffer); }
- (NSUInteger)allocatedSize { return [self length]; }
- (id)device                { return _device; }

/* The memory is write-combined and the GPU reads it through no cache of the processor's, so there is nothing to push
 * out: a no-op that is the truth about this memory, not an omission (and the method is macOS-only in any case). */
- (void)didModifyRange:(NSRange)range { (void)range; }

/* what was asked for does not change what was given: one kind of memory, described as what it is */
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return nil; }   /* every buffer is its own allocation; nil is Metal's answer for that */
- (NSUInteger)heapOffset                    { return 0; }
- (BOOL)isAliasable                         { return NO; }
/* a buffer is its own kernel allocation, as a texture is: there is nothing to alias within (a placement heap's included) */
- (void)makeAliasable
{
	objc_setAssociatedObject(self, &hm_heap_share_key, nil, OBJC_ASSOCIATION_RETAIN);   /* Metal gives the space back; the memory stays this buffer's */
	HM_ONCE("a buffer was asked to become aliasable; every buffer here is its own allocation and none aliases another\n");
}

/* the kernel holds the pages from allocation to release, so a buffer here is never volatile, whatever was asked */
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateEmpty) {
		HM_ONCE("a buffer was asked to become purgeable; the kernel does not purge GPU memory here, so it stays non-volatile\n");
	}
	return MTLPurgeableStateNonVolatile;
}

/* A texture over the buffer's own bytes (hakios-metal: Texture::overBuffer), when the rows are ones the TP takes from
 * memory as they lie: a pitch and a start that are multiples of 64 bytes. Rows that are not -- QuartzCore's
 * copy_image_to_texture hands an image's own row bytes, whatever its width made them -- are copied into a texture of
 * the GPU's layout instead, as the texture is made: a copy then, not a view, so a later write to the buffer is not seen
 * through it. Its one caller writes the buffer before and never after. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
{
	MTLTextureUsage usage;
	hakios_metal_texture *texture;

	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		hm_refusal(self, _cmd, "was given no MTLTextureDescriptor; it returns nil");
		return nil;
	}
	usage = [descriptor usage] == MTLTextureUsageUnknown ? (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)
							      : [descriptor usage];
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	texture = hakios_metal_texture_new_buffer(_buffer, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
						  (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage, (uint64_t)offset,
						  (uint64_t)bytesPerRow);
	if (texture == NULL && (bytesPerRow % 64 != 0 || offset % 64 != 0)) {
		const uint8_t *from = (const uint8_t *)hakios_metal_buffer_contents(_buffer) + offset;

		HM_ONCE("a texture over a buffer's rows of %lu bytes from %lu, which the GPU cannot take as they lie, is a copy of them, "
			"made now\n", (unsigned long)bytesPerRow, (unsigned long)offset);
		texture = hakios_metal_texture_new_levels([_device hakiosDevice], (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		/* (the rows the copy reads, from the caller's offset at the caller's stride, inside the buffer first) */
		if (texture != NULL && (hakios_metal_buffer_holds_region(_buffer, (uint64_t)offset, texture, (unsigned)[descriptor width],
									 (unsigned)[descriptor height], 0, (uint64_t)bytesPerRow, 0) != 0 ||
					hakios_metal_texture_replace(texture, 0, 0, (unsigned)[descriptor width], (unsigned)[descriptor height], from,
								     (uint64_t)bytesPerRow) != 0)) {
			hakios_metal_texture_free(texture);
			texture = NULL;
		}
	}
	if (texture == NULL) {
		hm_print("refused: a texture over a buffer (%lux%lu, pixel format %lu, rows of %lu bytes from %lu): %s; nil\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)bytesPerRow, (unsigned long)offset, hakios_metal_error());
		return nil;
	}
	return [[HakiosMetalTexture alloc] initWithHakiosDevice:_device texture:texture descriptor:descriptor usage:usage];
}

/* the SPI form QuartzCore sends: the image size beside the rows, which a single 2D level does not need */
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
			bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

/* debug markers name ranges for a GPU debugger; there is none here, and keeping nothing loses nothing */
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

/* ============================================================================================================
 * The texture: hakios-metal's GPU memory in the GPU's own layout, with Metal's vocabulary for a texture over it
 * ============================================================================================================ */

@implementation HakiosShadowWrite

- (instancetype)initWithTexture:(HakiosMetalTexture *)texture
{
	self = [super init];
	_root = [[texture hakiosShadowRoot] retain];
	[_root hakiosShadowPending:1];
	return self;
}

- (void)finish
{
	if (!_done) {
		[_root hakiosWriteBackShadow];
		[_root hakiosShadowPending:-1];
		_done = YES;
	}
}

- (void)dealloc
{
	if (!_done) {
		[_root hakiosShadowPending:-1];
	}
	[_root release];
	[super dealloc];
}

@end

@implementation HakiosMetalTexture

- (BOOL)hakiosMemoryless { return _memoryless; }

- (void)hakiosKeepMemoryAs:(const unsigned *)shape
{
	_poolable = YES;
	memcpy(_shape, shape, sizeof(_shape));
}

- (unsigned)hakiosStorageKind
{
	return _iosurface != NULL ? 0 : 1 + (unsigned)((_askedOptions >> MTLResourceStorageModeShift) & 0xf);
}

/* The four protocols a texture answers, declared at runtime because no base class brings them: the public <MTLTexture>
 * (compiled into this image by the @protocol() reference) and three of Metal.framework's own, which are in every process
 * that loaded Metal. Where Metal tests a texture's conformance at all it tests MTLTextureImplementation, not MTLTexture
 * (-[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], a render path); the compute path tests nothing. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLTexture), "MTLTexture");
	hm_adopt(self, objc_getProtocol("MTLTextureSPI"), "MTLTextureSPI");
	hm_adopt(self, objc_getProtocol("MTLTextureImplementation"), "MTLTextureImplementation");
	hm_adopt(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device texture:(hakios_metal_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage
{
	/* -[_MTLObjectWithLabel init] is the designated initialiser of a resource: _MTLResource adds no ivars and no
	 * initialiser of its own, and Apple's own texture chain ends in the same init */
	self = [super init];
	if (self == nil) {
		hakios_metal_texture_free(texture);
		return nil;
	}
	_device = [device retain];
	_texture = texture;
	_usage = usage;
	_askedOptions = [descriptor resourceOptions];
	_memoryless = [descriptor storageMode] == MTLStorageModeMemoryless;
	_allowGPUOptimizedContents = [descriptor allowGPUOptimizedContents];
	_uniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_texture != NULL && _parent == nil && _poolable && _iosurface == NULL) {
		hm_memoryless_give(_texture, _shape[0], _shape[1], _shape[2], _shape[3], _shape[4], _usage);
	} else if (_texture != NULL && (_parent == nil || _ownsView)) {
		hakios_metal_texture_free(_texture);   /* a command buffer still using it keeps its memory */
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	free(_shadowBase);
	if (_turnedSurface != NULL) {
		hakios_metal_texture_free(_turnedSurface);
	}
	[_parent release];
	if (_deallocator != nil) {
		_deallocator(_deallocBytes, _deallocLength);
		Block_release(_deallocator);
	}
	[_device release];
	[super dealloc];
}

- (hakios_metal_texture *)hakiosTexture { return _texture; }

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = Block_copy(deallocator);
	_deallocBytes = bytes;
	_deallocLength = length;
}

/* --- <MTLResource>: one kind of memory, described as what it is (the buffer says the same) --- */

- (id)device                                { return _device; }
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return nil; }
- (NSUInteger)heapOffset                    { return 0; }
- (BOOL)isAliasable                         { return NO; }

/* the layout's own bytes, every level and slice of it (the core's plan, which -heapTextureSizeAndAlignWithDescriptor:
 * answers with too, so that a heap counts a texture as it sized it); a view's are its parent's memory */
- (NSUInteger)allocatedSize
{
	return (NSUInteger)hakios_metal_texture_allocated_bytes(_texture);
}

/* a texture is its own kernel allocation, as a buffer is; there is no heap to alias within */
- (void)makeAliasable
{
	objc_setAssociatedObject(self, &hm_heap_share_key, nil, OBJC_ASSOCIATION_RETAIN);   /* Metal gives the space back; the memory stays this texture's */
	HM_ONCE("a texture was asked to become aliasable; every texture here is its own allocation and none aliases another\n");
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	if (state == MTLPurgeableStateVolatile || state == MTLPurgeableStateEmpty) {
		HM_ONCE("a texture was asked to become purgeable; the kernel does not purge GPU memory here, so it stays non-volatile\n");
	}
	return MTLPurgeableStateNonVolatile;
}

/* --- <MTLResourceSPI> --- */

/* complete the moment it exists: the memory is mapped and -replaceRegion: has copied when it returns; nothing is deferred
 * (CoreAnimation's finish_image waits on this, and NO would be a wait for ever) */
- (BOOL)isComplete                               { return YES; }
- (void)waitUntilComplete                        { }
- (MTLResourceOptions)unfilteredResourceOptions  { return _askedOptions; }
- (NSUInteger)protectionOptions                  { return 0; }   /* no protected memory on this port */
- (BOOL)isPurgeable                              { return NO; }
- (BOOL)doesAliasResource:(id)resource           { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (int)responsibleProcess                        { return 0; }   /* no accounting of GPU memory by process in this kernel */
- (void)setResponsibleProcess:(int)pid           { (void)pid; }

/* --- <MTLTexture>: the shape --- */

- (NSUInteger)width                 { return hakios_metal_texture_width(_texture); }
- (NSUInteger)height                { return hakios_metal_texture_height(_texture); }
- (NSUInteger)depth                 { return hakios_metal_texture_type(_texture) == MTLTextureType3D ? hakios_metal_texture_depth(_texture) : 1; }
- (MTLPixelFormat)pixelFormat       { return _ycbcr != 0 ? _ycbcrFormat : _reportedFormat != 0 ? _reportedFormat : (MTLPixelFormat)hakios_metal_texture_format(_texture); }
- (void)hakiosSetReportedFormat:(MTLPixelFormat)format { _reportedFormat = format; }
- (MTLTextureType)textureType       { return (MTLTextureType)hakios_metal_texture_type(_texture); }
- (MTLTextureUsage)usage            { return _usage; }
- (NSUInteger)mipmapLevelCount      { return hakios_metal_texture_levels(_texture); }
- (NSUInteger)arrayLength
{
	const unsigned type = hakios_metal_texture_type(_texture);

	return type == MTLTextureType2DArray || type == MTLTextureType1DArray ? hakios_metal_texture_depth(_texture) :
	       type == MTLTextureTypeCubeArray ? hakios_metal_texture_depth(_texture) / 6 : 1;
}
- (NSUInteger)sampleCount           { return hakios_metal_texture_samples(_texture); }
- (BOOL)isFramebufferOnly           { return NO; }    /* every texture here can be read back and written by the processor */
- (BOOL)allowGPUOptimizedContents   { return _allowGPUOptimizedContents; }
- (id)parentTexture                 { return _parent; }
- (NSUInteger)parentRelativeLevel   { return _parentLevel; }
- (NSUInteger)parentRelativeSlice   { return _parentSlice; }
- (id)rootResource                  { return self; }
- (id)buffer                        { return nil; }   /* not a view of an MTLBuffer either: the memory is the texture's own */
- (NSUInteger)bufferOffset          { return 0; }
- (NSUInteger)bufferBytesPerRow     { return (NSUInteger)hakios_metal_texture_bytes_per_row(_texture); }   /* the GPU's pitch */
- (IOSurfaceRef)iosurface           { return _iosurface; }
- (NSUInteger)iosurfacePlane        { return _iosurfacePlane; }
/* A surface whose rows the GPU cannot take as they lie (a pitch that is not a multiple of 64 bytes: a client that chose
 * its own bytesPerRow, 480 for a 120-pixel BGRA picture) is read through a copy of its rows in a texture of the GPU's
 * layout. The copy is made again whenever the surface's seed has moved, which IOSurface does on every unlock after a
 * write, at the moment the texture is bound for a draw -- so a draw sees the surface as it was when the draw was encoded,
 * which is what a sample of a surface another program is still writing could show anyway. A refresh waits while a command
 * buffer that draws into the copy has not written it back (_shadowPending): the refresh would overwrite that drawing. */
- (BOOL)hakiosIsShadow { return _parent != nil ? [_parent hakiosIsShadow] : _shadow; }
- (BOOL)hakiosIsTurned { return _turnedSurface != NULL; }
- (HakiosMetalTexture *)hakiosShadowRoot { return _parent != nil ? [_parent hakiosShadowRoot] : self; }

- (void)hakiosShadowPending:(int)delta
{
	os_unfair_lock_lock(&_shadowLock);
	_shadowPending += (unsigned)delta;
	os_unfair_lock_unlock(&_shadowLock);
}

- (void)hakiosSetTurned:(hakios_metal_texture *)surface rotation:(unsigned)rotation
{
	_turnedSurface = surface;
	_turn = rotation;
}

/* the framebuffer as drawn, turned into the surface the display scans out */
- (void)hakiosTurnInto:(hakios_metal_cb *)cb
{
	if (_turnedSurface != NULL && hakios_metal_cb_blit_rotated(cb, _texture, _turnedSurface, _turn) != 0) {
		HM_ONCE("refused: a turned framebuffer's copy into its surface: %s\n", hakios_metal_error());
	}
}

/* A copy a kernel or a pass may have written: its rows back into the surface, the surface's seed moving as for any
 * write, and the copy then current with it (the next refresh does not read back what was just written). */
- (void)hakiosWriteBackShadow
{
	if (_parent != nil) {
		[_parent hakiosWriteBackShadow];
		return;
	}
	if (!_shadow || _iosurface == NULL) {
		return;
	}
	os_unfair_lock_lock(&_shadowLock);
	if ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0 && !_shadowKernelWritten) {
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	/* Only the bytes the GPU changed from the base go back. CoreAnimation draws one surface (the App Library's
	 * snapshot) in several passes through several textures, each a copy of its own, and the next pass's copy is taken
	 * when it is encoded -- before the last one's command buffer has written back when the GPU is busy. Writing a
	 * whole copy back then put its stale rows over what the other pass drew: black bands that moved from frame to
	 * frame. Against the base, each copy carries only its own drawing, and passes into different parts merge. */
	const size_t bytes = IOSurfaceGetBytesPerRow(_iosurface) * IOSurfaceGetHeight(_iosurface);
	const double began = hm_fps_on() ? hm_now() : 0.0;   /* (read only for metal_fps, which alone uses it) */
	uint8_t *now = malloc(bytes);
	/* a surface somebody else changed is still owed a refresh: its bytes are not in this copy (read before the lock, which moves the seed) */
	const BOOL moved = IOSurfaceGetSeed(_iosurface) != _shadowSeed;

	if (now == NULL || IOSurfaceLock(_iosurface, 0, NULL) != kIOReturnSuccess) {
		free(now);
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	uint8_t *surface = IOSurfaceGetBaseAddress(_iosurface);

	memcpy(now, _shadowBase != NULL ? _shadowBase : surface, bytes);
	(void)hakios_metal_texture_read(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture), now,
					(uint64_t)IOSurfaceGetBytesPerRow(_iosurface));
	if (_shadowBase == NULL) {
		memcpy(surface, now, bytes);
	} else {
		shadow_merge(surface, now, _shadowBase, IOSurfaceGetBytesPerRow(_iosurface), IOSurfaceGetHeight(_iosurface));
	}
	IOSurfaceUnlock(_iosurface, 0, NULL);
	free(_shadowBase);
	_shadowBase = now;
	if (!moved) {
		_shadowSeed = IOSurfaceGetSeed(_iosurface);
	}
	if (began != 0.0) {
		hm_fps_shadow(NO, hm_now() - began);
	}
	os_unfair_lock_unlock(&_shadowLock);
}

/* A kernel is about to store into this copy (its dispatch says so; the copy's usage need not): from now on its rows go
 * back into the surface when the command buffer completes. A copy made for reading took no base to tell its own writes
 * from the surface's, so it is taken here -- the surface as the copy has it, while the surface has not moved since the
 * copy was taken (the copy is current when -setTexture: refreshed it); one that has moved goes back whole. */
- (void)hakiosKernelWritesShadow
{
	if (_parent != nil) {
		[_parent hakiosKernelWritesShadow];
		return;
	}
	if (!_shadow || _iosurface == NULL || _ycbcr != 0) {   /* (planes converted to RGBA are not written back) */
		return;
	}
	os_unfair_lock_lock(&_shadowLock);
	if (_shadowKernelWritten) {
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	_shadowKernelWritten = YES;
	if (_shadowBase != NULL || IOSurfaceGetSeed(_iosurface) != _shadowSeed ||
	    IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	const size_t bytes = IOSurfaceGetBytesPerRow(_iosurface) * IOSurfaceGetHeight(_iosurface);

	_shadowBase = malloc(bytes);
	if (_shadowBase != NULL) {
		memcpy(_shadowBase, IOSurfaceGetBaseAddress(_iosurface), bytes);
	}
	IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	os_unfair_lock_unlock(&_shadowLock);
}

- (void)hakiosShadow:(IOSurfaceRef)surface
{
	[self hakiosSetIOSurface:surface plane:0];
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}

/* A '420f' or '420v' surface sampled as Metal's private format 500. Apple's texture unit converts YCbCr to RGB as it
 * samples, and CoreAnimation's shader (fixed_frag_lph_cph) takes the sample as the colour: it does no conversion of
 * its own. The A6xx texture unit has no such conversion -- it returns (Y, Cb, Cr) as they are (probe 9m2), which drew
 * the home screen's wallpaper with its orange pink and its teal olive. So such a texture is an RGBA8 copy converted
 * here, from the surface's matrix (its IOSurfaceYCbCrMatrix attachment: BT.709 when it says so, BT.601 otherwise,
 * which is what the wallpaper's own HEIC declares) and range, made again when the surface's seed moves as the other
 * copies are. Each 2x2 block of luma takes its one chroma sample (the 4:2:0 siting). */
- (void)hakiosShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	CFTypeRef matrix = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));

	_ycbcr = 1;
	_ycbcrFormat = format;
	if (matrix != NULL) {
		if (CFGetTypeID(matrix) == CFStringGetTypeID() && CFStringFind((CFStringRef)matrix, CFSTR("709"), 0).location != kCFNotFound) {
			_ycbcr = 2;
		}
		CFRelease(matrix);
	}
	_ycbcrFull = IOSurfaceGetPixelFormat(surface) != 0x34323076;   /* not '420v' */
	[self hakiosShadow:surface];
}

static uint8_t hm_clamp8(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f); }

- (void)hakiosConvertYCbCr
{
	const size_t w = hakios_metal_texture_width(_texture), h = hakios_metal_texture_height(_texture);
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	/* Kr, Kb of the matrix; G from Y = Kr R + Kg G + Kb B */
	const float kr = _ycbcr == 2 ? 0.2126f : 0.299f, kb = _ycbcr == 2 ? 0.0722f : 0.114f, kg = 1.0f - kr - kb;
	const float ys = _ycbcrFull ? 1.0f : 255.0f / 219.0f, yo = _ycbcrFull ? 0.0f : 16.0f, cs = _ycbcrFull ? 1.0f : 255.0f / 224.0f;
	uint8_t *rows = malloc(w * h * 4);

	if (rows == NULL || luma == NULL || chroma == NULL || cw == 0 || ch == 0) {
		free(rows);
		return;
	}
	for (size_t j = 0; j < h; j++) {
		const uint8_t *yl = luma + j * lumaRow, *cl = chroma + MIN(j / 2, ch - 1) * chromaRow;
		uint8_t *out = rows + j * w * 4;

		for (size_t i = 0; i < w; i++) {
			const size_t c = MIN(i / 2, cw - 1) * 2;

			/* RGB8_420_2P (540) is the planes as they are, the chroma at each pixel: R Cr, G Y, B Cb. VideoToolbox's
			 * converter samples it, takes (G, B, R) as (Y, Cb, Cr) and applies the matrix itself; converted here
			 * too, the live wallpaper came out in colours it never had. */
			if (_ycbcrFormat == (MTLPixelFormat)540) {
				out[4 * i] = cl[c + 1];
				out[4 * i + 1] = yl[i];
				out[4 * i + 2] = cl[c];
				out[4 * i + 3] = 255;
				continue;
			}
			const float y = (yl[i] - yo) * ys, cb = (cl[c] - 128.0f) * cs, cr = (cl[c + 1] - 128.0f) * cs;
			const float r = y + 2.0f * (1.0f - kr) * cr, b = y + 2.0f * (1.0f - kb) * cb;
			const float g = (y - kr * r - kb * b) / kg;

			out[4 * i] = hm_clamp8(r);
			out[4 * i + 1] = hm_clamp8(g);
			out[4 * i + 2] = hm_clamp8(b);
			out[4 * i + 3] = 255;
		}
	}
	(void)hakios_metal_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows, (uint64_t)w * 4);
	free(rows);
}

- (void)hakiosRefreshShadow
{
	if (_parent != nil) {
		[_parent hakiosRefreshShadow];   /* the rows a view reads are its parent's, copy included */
		return;
	}
	uint32_t seed;

	if (!_shadow || _iosurface == NULL) {
		return;
	}
	os_unfair_lock_lock(&_shadowLock);
	seed = IOSurfaceGetSeed(_iosurface);
	if (_shadowPending != 0 || seed == _shadowSeed) {
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		os_unfair_lock_unlock(&_shadowLock);
		return;
	}
	const double began = hm_fps_on() ? hm_now() : 0.0;   /* (read only for metal_fps, which alone uses it) */
	if (_ycbcr != 0) {
		[self hakiosConvertYCbCr];
	} else {
		(void)hakios_metal_texture_replace(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture),
						   IOSurfaceGetBaseAddress(_iosurface), (uint64_t)IOSurfaceGetBytesPerRow(_iosurface));
		/* a copy something writes keeps what it took, for -hakiosWriteBackShadow to tell its own drawing from */
		if ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0 || _shadowKernelWritten) {
			const size_t bytes = IOSurfaceGetBytesPerRow(_iosurface) * IOSurfaceGetHeight(_iosurface);

			if (_shadowBase == NULL) {
				_shadowBase = malloc(bytes);
			}
			if (_shadowBase != NULL) {
				memcpy(_shadowBase, IOSurfaceGetBaseAddress(_iosurface), bytes);
			}
		}
	}
	IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	_shadowSeed = seed;
	if (began != 0.0) {
		hm_fps_shadow(YES, hm_now() - began);
	}
	os_unfair_lock_unlock(&_shadowLock);
}

- (void)hakiosSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (surface != NULL) {
		CFRetain(surface);
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	_iosurface = surface;
	_iosurfacePlane = plane;
}
- (BOOL)isShareable                 { return NO; }
- (BOOL)isSparse                    { return NO; }
- (NSUInteger)firstMipmapInTail     { return 0; }
- (NSUInteger)tailSizeInBytes       { return 0; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
/* the identity: red 2, green 3, blue 4, alpha 5 (MTLTextureSwizzle). The catch-all's zeros would be four
 * MTLTextureSwizzleZero, a texture every channel of which reads 0. */
- (MTLTextureSwizzleChannels)swizzle { return _swizzled ? _swizzle : MTLTextureSwizzleChannelsDefault; }

/* what an argument buffer holds for this texture: the core's id, which a draw or dispatch reading the buffer finds the
 * texture by (a view of a level or slices is a texture of its own, with its own) */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_texture_resource_id(_texture) };

	return rid;
}

/* A shared texture handle names GPU memory to another process; the kernel's allocations are per client here. */
- (id)newSharedTextureHandle
{
	hm_refusal(self, _cmd, "has no shared textures to hand across processes; it returns nil");
	return nil;
}

/* A view is a second descriptor over the same memory. The one this plug-in makes is the view that changes nothing --
 * same format, type, every level, every slice -- which is what sokol-gfx asks for every image it samples (it binds
 * views, never images): such a view IS the texture under a second object, so it shares the parent's hakios texture and
 * keeps the parent alive. A view that reinterprets the format or picks out levels needs a descriptor of its own, which
 * hakios-metal does not make yet; LOUD because of what a quiet nil did in the earlier plug-in: CoreAnimation's
 * update_image stored it, unchecked, over a texture it already had, and images composited as nothing. */
- (id)hakiosViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels
			 slices:(NSRange)slices asked:(SEL)cmd
{
	HakiosMetalTexture *view;
	hakios_metal_texture *own = NULL;
	BOOL asReported = NO;
	/* the texture's slices, as Metal counts a view's: a 2D array's layers, a cube's six faces, one for the rest */
	const NSUInteger allSlices = [self textureType] == MTLTextureType2DArray || [self textureType] == MTLTextureType1DArray ? [self arrayLength] :
				     [self textureType] == MTLTextureTypeCubeArray ? 6 * [self arrayLength] : [self textureType] == MTLTextureTypeCube ? 6 : 1;

	/* the whole texture as it is shares its handle; anything else (a level, a slice, another format of the same size a
	 * pixel -- MPS takes each level of a pyramid so) is the core's own view of the same memory */
	if (pixelFormat != [self pixelFormat] || type != [self textureType] || levels.location != 0 ||
	    levels.length != [self mipmapLevelCount] || slices.location != 0 || slices.length != allSlices) {
		/* (an rt8 texture answers the format asked; the same format asked of its view is the 8-bit one the core holds. An
		 * 'l10r' surface's texture answers BGRA8 over BGR10A2: a BGRA8 view of it, sRGB or not, is BGR10A2 too) */
		const unsigned held = hakios_metal_texture_format(_texture);
		asReported = _reportedFormat != 0 &&
			     (pixelFormat == _reportedFormat ||
			      (held == MTLPixelFormatBGR10A2Unorm && (_reportedFormat == MTLPixelFormatBGRA8Unorm || _reportedFormat == MTLPixelFormatBGRA8Unorm_sRGB) &&
			       (pixelFormat == MTLPixelFormatBGRA8Unorm || pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB)));
		own = hakios_metal_texture_new_view(_texture, asReported ? held : (unsigned)pixelFormat, (unsigned)type, (unsigned)levels.location, (unsigned)levels.length,
						    (unsigned)slices.location, (unsigned)slices.length);
		if (own == NULL) {
			hm_print("refused: -[%s %s] format %lu type %lu levels %lu+%lu slices %lu+%lu of a texture of format %lu type %lu "
				 "with %lu levels: %s; it returns nil\n",
				 class_getName(object_getClass(self)), sel_getName(cmd), (unsigned long)pixelFormat, (unsigned long)type,
				 (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
				 (unsigned long)slices.length, (unsigned long)[self pixelFormat], (unsigned long)[self textureType],
				 (unsigned long)[self mipmapLevelCount], hakios_metal_error());
			return nil;
		}
	}
	view = [[HakiosMetalTexture alloc] init];   /* -[_MTLObjectWithLabel init], as the designated initialiser above */
	if (view == nil) {
		if (own != NULL) hakios_metal_texture_free(own);
		return nil;
	}
	view->_parent = [self retain];
	view->_device = [_device retain];
	view->_texture = own != NULL ? own : _texture;
	view->_ownsView = own != NULL;
	view->_parentLevel = levels.location;
	view->_parentSlice = slices.location;
	view->_usage = _usage;
	view->_askedOptions = _askedOptions;
	/* (the whole texture answers as it does; a view of another format held as the format asked answers that one, the rest their own) */
	view->_reportedFormat = own == NULL ? _reportedFormat : asReported ? pixelFormat : 0;
	view->_memoryless = _memoryless;
	view->_allowGPUOptimizedContents = _allowGPUOptimizedContents;
	view->_uniqueIdentifier = hm_next_resource_id();
	if (_iosurface != NULL) {
		view->_iosurface = (IOSurfaceRef)CFRetain(_iosurface);
		view->_iosurfacePlane = _iosurfacePlane;
	}
	return view;
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:[self textureType]
					levels:NSMakeRange(0, [self mipmapLevelCount]) slices:NSMakeRange(0, 1) asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	HakiosMetalTexture *view = [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
	hakios_metal_texture *swizzled;

	if (view == nil || (swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen &&
			    swizzle.blue == MTLTextureSwizzleBlue && swizzle.alpha == MTLTextureSwizzleAlpha)) {
		return view;
	}
	/* the same memory through a descriptor of its own, its swizzle over the view's (the core composes them) */
	swizzled = hakios_metal_texture_new_swizzled(view->_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (swizzled == NULL) {
		hm_print("refused: a view swizzled (%u %u %u %u): %s; it returns nil\n", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha,
			 hakios_metal_error());
		[view release];
		return nil;
	}
	if (view->_ownsView) hakios_metal_texture_free(view->_texture);
	view->_texture = swizzled;
	view->_ownsView = YES;
	view->_swizzled = YES;
	view->_swizzle = swizzle;
	return view;
}

/* --- <MTLTexture>: the bytes --- */

/* a level or slice this texture has not got, a region with depth, or no bytes at all: refused by name and nothing is
 * copied, because a copy into level 0 instead would read as a result */
- (BOOL)hakiosRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(const void *)bytes isFor:(const char *)what
{
	const BOOL layered = hm_layered(hakios_metal_texture_type(_texture));
	if (level >= hakios_metal_texture_levels(_texture) || (slice != 0 && !(layered && slice < hakios_metal_texture_depth(_texture)))) {
		hm_print("refused: %s of level %lu, slice %lu: this texture has %u level(s) and one slice; nothing is copied\n",
			 what, (unsigned long)level, (unsigned long)slice, hakios_metal_texture_levels(_texture));
		return NO;
	}
	if ((region.origin.z != 0 || region.size.depth != 1) && hakios_metal_texture_type(_texture) != MTLTextureType3D) {
		hm_print("refused: %s of a region at z %lu with depth %lu: a 2D texture has z 0 and depth 1; nothing is copied\n",
			 what, (unsigned long)region.origin.z, (unsigned long)region.size.depth);
		return NO;
	}
	if (bytes == NULL) {
		hm_print("refused: %s with no bytes; nothing is copied\n", what);
		return NO;
	}
	return YES;
}

/* The 4-argument form is Apple's own convenience over the 6-argument one: -[IOGPUMetalTexture replaceRegion:mipmapLevel:
 * withBytes:bytesPerRow:] sends the 6-argument form with slice 0 and bytesPerImage 0, and AGXTexture overrides only the
 * 6-argument forms. The same shape here, so that one implementation holds every rule. */
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"replaceRegion"]) {
		return;
	}
	/* a 2D array's layer SLICE, or a cube's face: the core's slice copy, one slice at the layer */
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						    (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	/* a 3D texture's slices, each image BYTES_PER_IMAGE further on in the caller's memory (ignored for one image) */
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						    (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes,
						    bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	/* BYTES_PER_ROW is the CALLER's stride for the caller's memory; the texture's rows are hakios-metal's pitch apart, and
	 * the core copies row by row between the two (a region outside the texture, or a stride shorter than its rows, is
	 * its refusal, with the numbers) */
	/* a shadow is 2D with one level: its copy is current before the write, and goes back into the surface after it */
	const BOOL shadow = [self hakiosIsShadow];

	if (shadow) {
		[self hakiosRefreshShadow];
		[self hakiosKernelWritesShadow];
	}
	if (hakios_metal_texture_replace_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					       (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: replaceRegion of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	} else if (shadow) {
		[self hakiosWriteBackShadow];
	}
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"getBytes"]) {
		return;
	}
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						 (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						 (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes, bytesPerRow,
						 bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	[self hakiosRefreshShadow];
	if (hakios_metal_texture_read_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					    (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: getBytes of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	}
}

/* --- <MTLTextureSPI> --- */

- (BOOL)isCompressed                      { return NO; }   /* linear rows; no lossless compression on this GPU's path */
- (NSInteger)compressionFeedback          { return 0; }
- (BOOL)isDrawable                        { return NO; }   /* no CAMetalLayer hands these out */
- (unsigned)swizzleKey                    { return 0; }    /* the identity swizzle's key */
- (NSUInteger)numFaces                    { return 1; }    /* a cube has six; this is not one */
- (NSUInteger)rotation                    { return 0; }
- (uint64_t)uniqueIdentifier              { return _uniqueIdentifier; }
- (uint64_t)gpuHandle                     { return _uniqueIdentifier; }
- (uint64_t)gpuAddress                    { return hakios_metal_texture_gpu_address(_texture); }   /* real: the Bo's */
- (uint64_t)sparseSurfaceDefaultValue     { return 0; }    /* nothing is sparse, so nothing is unmapped */

/* the index in a resource table, for argument buffers: there is no table here (the dispatch binds by descriptor), so the
 * answer is 0 and the line is what makes a caller that writes it somewhere readable in the log */
- (NSUInteger)resourceIndex
{
	HM_ONCE("a texture's resourceIndex was asked for; this plug-in has no resource table (no argument buffers), and answers 0\n");
	return 0;
}

/* --- <MTLTextureImplementation> --- */

/* what Metal's diagnostics print for this texture; the argument is Apple's indent level */
- (NSString *)formattedDescription:(NSUInteger)level
{
	(void)level;
	return [NSString stringWithFormat:@"<%s %p \"%@\": %lux%lu, pixel format %lu, usage %#lx, rows %lu bytes apart (the GPU's "
					  "pitch), GPU address %#llx, id %llu>", class_getName(object_getClass(self)), self, [self label],
					  (unsigned long)[self width], (unsigned long)[self height], (unsigned long)[self pixelFormat],
					  (unsigned long)_usage, (unsigned long)[self bufferBytesPerRow],
					  (unsigned long long)hakios_metal_texture_gpu_address(_texture), (unsigned long long)_uniqueIdentifier];
}

@end

/* ============================================================================================================
 * The sampler state: four TEX_SAMP words of hakios-metal's, under Metal's own base class
 * ============================================================================================================ */

@implementation HakiosMetalDepthStencilState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_device = [device retain];
	_label = [[descriptor label] copy];
	_compare = (unsigned)[descriptor depthCompareFunction];
	_write = [descriptor isDepthWriteEnabled];
	/* a face Metal leaves nil is its default, Always / Keep / Keep / Keep with all-ones masks; the test is on only when
	 * some face can change a pixel's fate or the stencil, so that a state with the default faces costs no stencil
	 * registers and binds on a pass with no stencil attachment as Metal lets it */
	{
		MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil], [descriptor backFaceStencil] };
		struct hakios_metal_stencil_face *out[2] = { &_front, &_back };

		for (int i = 0; i < 2; i++) {
			MTLStencilDescriptor *f = faces[i];
			struct hakios_metal_stencil_face *o = out[i];

			o->compare = f != nil ? (unsigned)[f stencilCompareFunction] : (unsigned)MTLCompareFunctionAlways;
			o->stencil_fail = f != nil ? (unsigned)[f stencilFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->depth_fail = f != nil ? (unsigned)[f depthFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->pass = f != nil ? (unsigned)[f depthStencilPassOperation] : (unsigned)MTLStencilOperationKeep;
			o->read_mask = f != nil ? (unsigned)[f readMask] & 0xff : 0xff;
			o->write_mask = f != nil ? (unsigned)[f writeMask] & 0xff : 0xff;
			if (o->compare != (unsigned)MTLCompareFunctionAlways || o->stencil_fail != (unsigned)MTLStencilOperationKeep ||
			    o->depth_fail != (unsigned)MTLStencilOperationKeep || o->pass != (unsigned)MTLStencilOperationKeep) {
				_stencil = YES;
			}
		}
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = { 0 }; return r; }   /* argument buffers are not served */
- (unsigned)hakiosDepthCompare { return _compare; }
- (BOOL)hakiosDepthWrite { return _write; }
- (BOOL)hakiosStencil { return _stencil; }
- (const struct hakios_metal_stencil_face *)hakiosStencilFront { return &_front; }
- (const struct hakios_metal_stencil_face *)hakiosStencilBack { return &_back; }

@end

@implementation HakiosMetalSamplerState

/* the base declares <MTLSamplerStateSPI>, which adopts the public protocol; declared again here so that a
 * conformsToProtocol: on the public name is a static yes whatever the SPI's adoption list says in this Metal */
+ (void)load
{
	hm_adopt(self, @protocol(MTLSamplerState), "MTLSamplerState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device sampler:(hakios_metal_sampler *)sampler descriptor:(MTLSamplerDescriptor *)descriptor
{
	/* the designated initialiser, given only what -newSamplerStateWithDescriptor: has already checked it accepts: it
	 * keeps the device (retained), the label (copied) and the pixel format, and answers <MTLSamplerState> from them */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_sampler_free(sampler);
		return nil;
	}
	_hakiosSampler = sampler;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_hakiosSampler != NULL) {
		hakios_metal_sampler_free(_hakiosSampler);   /* a dispatch copied its four words; nothing in flight points at it */
	}
	[super dealloc];
}

- (hakios_metal_sampler *)hakiosSampler { return _hakiosSampler; }

/* The base's -gpuResourceID is -gpuHandle is -uniqueIdentifier, and the last is a nil-stub: a sampler would have
 * gpuResourceID 0, which an argument-buffer encoder would write as a handle. uniqueIdentifier is answered from the
 * textures' counter (never 0, never an address); gpuResourceID is the core's id, what an argument buffer holds for the
 * sampler and a draw or dispatch reading it finds the sampler by. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_sampler_resource_id(_hakiosSampler) };

	return rid;
}

@end

/* ============================================================================================================
 * The compute pipeline state: one compiled kernel
 * ============================================================================================================ */

@implementation HakiosMetalComputePipelineState

+ (void)load
{
	hm_adopt(self, @protocol(MTLComputePipelineState), "MTLComputePipelineState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device kernel:(hakios_metal_kernel *)kernel descriptor:(id)descriptor
{
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_kernel_free(kernel);
		return nil;
	}
	_device = [device retain];
	_kernel = kernel;
	_label = [[descriptor label] copy];
	return self;
}

- (void)dealloc
{
	if (_kernel != NULL) {
		hakios_metal_kernel_free(_kernel);   /* a dispatch in flight keeps its own reference */
	}
	[_device release];
	[_label release];
	[super dealloc];
}

- (hakios_metal_kernel *)hakiosKernel { return _kernel; }

/* the three numbers the base class answers with nothing: they come from whoever compiled the kernel */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return hakios_metal_kernel_max_threads(_kernel); }
- (NSUInteger)threadExecutionWidth          { return hakios_metal_kernel_execution_width(_kernel); }
- (NSUInteger)staticThreadgroupMemoryLength { return hakios_metal_kernel_threadgroup_memory(_kernel); }
/* an explicit imageblock is a W x H tile of elements, so a block of DIMENSIONS takes w * h * bytes; 0 for a kernel without one */
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions
{
	return dimensions.width * dimensions.height * hakios_metal_kernel_imageblock_bytes(_kernel);
}
- (id)device                                { return _device; }
- (NSString *)label                         { return _label; }
- (BOOL)supportIndirectCommandBuffers       { return NO; }   /* a dispatch's grid is read here, not by the GPU */

@end

/* ============================================================================================================
 * The command queue
 * ============================================================================================================ */

/* Apple's own semaphore on the queue, by name. A Metal that keeps it elsewhere is said out loud: the right answer then
 * is to find out, not to run with a queue that blocks on its 64th command buffer without a word. */
static dispatch_semaphore_t
hm_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_commandBufferSemaphore");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _commandBufferSemaphore in this Metal: the slot every command buffer "
				 "takes cannot be given back, and a queue will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Apple's own completion-queue ivar, for the same reason: the base class's getter reads it, so a queue made from a
 * descriptor that carried one must read back as what it is */
static Ivar
hm_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_completionQueue");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _completionQueue in this Metal; -setCompletionQueue: keeps it in the plug-in's own field\n");
		}
	}
	return ivar;
}

@implementation HakiosMetalCommandQueue

+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandQueue), "MTLCommandQueue");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor
{
	/* the initialiser IOGPUMetalCommandQueue sends to super; the descriptor must not be nil (the base asserts) */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_queue = hakios_metal_queue_new([device hakiosDevice]);
	if (_queue != NULL && hm_fps_on()) {
		/* (once per process: what the encoder's memory costs on this processor, and what a clock read costs) */
		static dispatch_once_t probed;
		dispatch_once(&probed, ^{
			double m[6];
			double t0 = hm_now();
			volatile double sink = 0;
			for (unsigned i = 0; i < 1000; i++) sink += hm_now();
			const double clockNs = (hm_now() - t0) * 1e9 / 1000;
			uint64_t tp = 0;
			const double t1 = hm_now();
			for (unsigned i = 0; i < 1000; i++) __asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(tp));
			const double tpNs = (hm_now() - t1) * 1e9 / 1000;
			hakios_metal_memory_probe([device hakiosDevice], m);
			hm_print("fps: ... probe (ns a 64-byte line): GPU buffer stores %.0f sequential 16B / %.0f one 4B a line; loads %.0f one 4B a line / %.0f whole; "
				 "heap stores %.0f, loads %.0f; hm_now() %.0f ns, TPIDR_EL0 read %.0f ns (%g)\n", m[0], m[1], m[2], m[3], m[4], m[5], clockNs, tpNs, sink * 0);
		});
	}
	if (_queue == NULL) {
		hm_print("refused: a command queue: %s\n", hakios_metal_error());
		[self release];
		return nil;
	}
	{
		/* boot-arg metal_defer=1: this queue's command buffers recorded by a thread of hakios-metal's own (deferred
		 * recording), so that the window server's render thread does not wait for each draw's encoding (some 40 us a
		 * draw on the phone, 2 November) */
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_defer=1") != NULL) {
			hakios_metal_queue_set_deferred(_queue, 1);
			HM_ONCE("command buffers recorded deferred, by a thread of hakios-metal's (metal_defer=1)\n");
		}
	}
	_device = [device retain];
	HM_ONCE("a command queue takes %lu command buffers at a time (maxCommandBufferCount); each one waits on the queue's "
		"semaphore in -[_MTLCommandBuffer initWithQueue:...], and this plug-in gives the slot back when the buffer "
		"completes%s\n", (unsigned long)[self maxCommandBufferCount],
		hm_queue_semaphore(self) != nil ? "" : ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (void)dealloc
{
	if (_queue != NULL) {
		hakios_metal_queue_free(_queue);
	}
	[_device release];
	[_completionQueue release];   /* only the plug-in's own copy; Apple's ivar is -[_MTLCommandQueue dealloc]'s */
	if (_deferred != NULL) {
		dispatch_release(_deferred);   /* every block on it holds a command buffer, which holds this queue: none is left */
	}
	[super dealloc];
}

- (hakios_metal_queue *)hakiosQueue { return _queue; }
- (id)device { return _device; }

- (id)commandBuffer
{
	return [[[HakiosMetalCommandBuffer alloc] initWithHakiosQueue:self] autorelease];
}

/* retained and unretained references are the same here: hakios-metal keeps every buffer and kernel a command buffer
 * names alive until the GPU is done with it, whatever the application releases meanwhile */
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }

- (id)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
	if (descriptor != nil && [descriptor errorOptions] != MTLCommandBufferErrorOptionNone) {
		HM_ONCE("a command buffer was asked for with error options %lu (encoder execution status); the error this "
			"plug-in reports is hakios-metal's sentence, without per-encoder status\n", (unsigned long)[descriptor errorOptions]);
	}
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }   /* there is no GPU capture tool to mark a boundary for */

/*
 * What the system's daemons send a queue first (backboardd and mediaserverd: 58 -setGPUPriority: and 30
 * -setCompletionQueue: in a hundred seconds, each one an unrecognized-selector abort until answered). Both are required
 * members of <MTLCommandQueueSPI>, which is declared in the AGX bundle and so in no process here. -setGPUPriority: is
 * not bookkeeping in Apple's driver -- the number goes to the GPU's scheduler -- but hakios-metal has one ring and one
 * priority, so the number is remembered, reported back and said once not to schedule anything. The range check is
 * Apple's own (0..5, and 3 is background-only), and like Apple's it reports rather than refuses.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		HM_ONCE("GPU priority %lu is outside what Apple's _validateGPUPriority allows (0..5, 3 background-only); kept as asked\n",
			(unsigned long)priority);
	}
	HM_ONCE("a GPU priority of %lu was asked for; this plug-in has one ring and one priority, so the number is remembered "
		"and reported back but nothing schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		HM_ONCE("a GPU priority offset of %u is ignored: one ring has no bands to be placed in\n", (unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	HM_ONCE("a background GPU priority of %lu was asked for; remembered, not honoured, as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/* SERVED: the dispatch queue a daemon wants its completion handlers on, so that none runs on its render thread. Kept
 * in Apple's own ivar so that the base class's getter and this plug-in read the same thing. */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = hm_completion_ivar();
	dispatch_queue_t held = ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

- (dispatch_queue_t)hakiosCompletionQueue
{
	Ivar ivar = hm_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

/* A command buffer that waits for an event is committed to the GPU on _deferred once the value has come; every buffer
 * committed after it, while one is held, goes the same way, so that the queue's order is the order they reach the GPU
 * in (Metal's: a queue's buffers run in commit order). */
- (BOOL)hakiosDeferring
{
	return __atomic_load_n(&_deferring, __ATOMIC_ACQUIRE) != 0;
}

- (void)hakiosDefer:(dispatch_block_t)commit
{
	@synchronized (self) {
		if (_deferred == NULL) {
			_deferred = dispatch_queue_create("hakios.metal.deferred-commits", DISPATCH_QUEUE_SERIAL);
		}
	}
	__atomic_add_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	dispatch_async(_deferred, ^{
		commit();
		__atomic_sub_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	});
}

@end

/* ============================================================================================================
 * The command buffer: hakios-metal's, with Metal's handlers and slot bookkeeping around it
 * ============================================================================================================ */

/*
 * Small bytes for a stage -- -setVertexBytes:, -setFragmentBytes:, -setBytes:, the path renderer's cut rectangles -- in
 * arenas of HM_ARENA_BYTES that a command buffer takes from a pool and gives back when it is freed, its GPU work done.
 * Each had a buffer of its own before, made through the kernel at about a millisecond: once path_blit's rectangles came
 * this way that was 25 buffers a frame, and every draw of the home screen paid 70 us for them on average
 * (logs/063415-run.log: 520 to 546 buffers made in 2 s, 45 before).
 */
#define HM_ARENA_BYTES (64 * 1024)
#define HM_ARENA_ALIGN 256          /* (as a constant buffer's binding wants it) */
#define HM_ARENA_POOL 32
static pthread_mutex_t hm_arena_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *hm_arena_pool;

/* an arena, retained: the pool's or a new one */
static HakiosMetalBuffer *
hm_arena_take(id<MTLDevice> device)
{
	HakiosMetalBuffer *arena = nil;

	pthread_mutex_lock(&hm_arena_lock);
	if ([hm_arena_pool count] != 0) {
		arena = [[hm_arena_pool lastObject] retain];
		[hm_arena_pool removeLastObject];
	}
	pthread_mutex_unlock(&hm_arena_lock);
	return arena != nil ? arena : [device newBufferWithLength:HM_ARENA_BYTES options:0];
}

static void
hm_arenas_give(NSArray *arenas)
{
	pthread_mutex_lock(&hm_arena_lock);
	if (hm_arena_pool == nil) hm_arena_pool = [[NSMutableArray alloc] init];
	for (HakiosMetalBuffer *arena in arenas) {
		if ([hm_arena_pool count] < HM_ARENA_POOL) [hm_arena_pool addObject:arena];
	}
	pthread_mutex_unlock(&hm_arena_lock);
}

/* ---------------------------------------------------------------------------------------------------------------------------------
 * boot-arg metal_glyphdump=N (default 0: nothing is recorded, nothing is drawn or encoded differently): a bisect for the lock-screen
 * clock's streaks. The first N command buffers of SpringBoard that hold a pass of RenderBox's glyph chain (path_distance,
 * path_interior, plane_color, accumulator_color, filter_distance, filter_blur, primitive_image: the names metal_rbtrace uses) are
 * read back once the GPU has completed them. At the end of each such pass its colour attachments and its stencil plane are copied by
 * the 2D engine into linear snapshots of their own (the pass's own state: later passes of the buffer reuse the targets; the S8
 * plane is tiled, the CPU cannot address it, and is copied out as a tiled 8-bit image into an R8Uint texture); a memoryless
 * attachment is reported as not readable. The completion handler then logs each snapshot as plugin/glyph_dump.h digests it ("gdump:"
 * lines: format, size, pitch, the area drawn, a 48 x 12 grid, the per-column min/max over all rows of the first 200 columns, and the
 * count of columns that are constant over all rows). At most 8 passes a buffer and, over the whole boot, HM_GD_LINES lines.
 * --------------------------------------------------------------------------------------------------------------------------------- */
#define HM_GD_LINES 2048         /* the log's budget for the boot, whatever N is (sdfdump 3: 8 owner passes and 8 SDF producers, see HM_SD3_LINES) */
#define HM_GD_PASSES 8           /* passes recorded of one command buffer */
#define HM_GD_PLANES 9           /* 8 colour attachments and the stencil plane */

static const char *const hm_gd_names[] = {"path_distance", "path_interior", "plane_color", "accumulator_color", "filter_distance", "filter_blur",
					  "primitive_image", "uber_"};   /* (uber_, bit 7: RenderBox's uber shader in a draw that samples a format 94
										  * texture, i.e. the glyph chain's output drawn into the layer) */

static unsigned
hm_gd_budget(void)
{
	static unsigned n;
	static int known;

	if (!known) {
		n = strcmp(getprogname(), "SpringBoard") == 0 ? hm_boot_arg_uint("metal_glyphdump=") : 0;
		known = 1;
	}
	return n;
}

/* the glyph-chain pipelines in PROGRAM's name, as a bit each (the names are those hm_rbtrace_chain has, without "_fragment") */
static unsigned
hm_gd_chain_bits(const char *program)
{
	unsigned bits = 0;

	for (unsigned i = 0; program != NULL && i < sizeof(hm_gd_names) / sizeof(hm_gd_names[0]); i++) {
		if (strstr(program, hm_gd_names[i]) != NULL) bits |= 1u << i;
	}
	return bits;
}

struct hm_gd_plane {
	hakios_metal_texture *snap;         /* the linear copy (owned), NULL when there is none */
	unsigned index, format, width, height, bpp;   /* the attachment (8 the stencil plane) */
	char note[96];                      /* why there is no snapshot */
};

@interface HMGlyphPass : NSObject {
@public
	unsigned progs, serial;                     /* the pipelines drawn; the pass's place in the buffer */
	unsigned count;
	struct hm_gd_plane plane[HM_GD_PLANES];
}
@end

@implementation HMGlyphPass
- (void)dealloc
{
	for (unsigned i = 0; i < count; i++) {
		if (plane[i].snap != NULL) hakios_metal_texture_free(plane[i].snap);
	}
	[super dealloc];
}
@end

static unsigned hm_gd_lines_used;
static pthread_mutex_t hm_gd_lock = PTHREAD_MUTEX_INITIALIZER;

static void
hm_gd_emit(void *context, const char *line)
{
	(void)context;
	hm_print("%s\n", line);
	hm_gd_lines_used++;
}

/* the copies of one pass's attachments, recorded into CB after the pass (the buffer's order: the 2D engine's copy closes the pass,
 * then reads what its draws wrote). A refused copy is left out and noted, never failing the buffer. */
static HMGlyphPass *
hm_gd_snapshot(hakios_metal_cb *cb, hakios_metal_device *device, const struct hakios_metal_render_pass *pass, unsigned progs, unsigned serial)
{
	HMGlyphPass *gp = [[HMGlyphPass alloc] init];

	gp->progs = progs;
	gp->serial = serial;
	hakios_metal_cb_skip_refused(cb, 1);
	for (unsigned i = 0; i < 9; i++) {
		hakios_metal_texture *t = i == 0 ? pass->color0 : i < 8 ? pass->more[i - 1].texture : pass->stencil;
		struct hm_gd_plane *pl = &gp->plane[gp->count];
		const unsigned level = i == 0 ? pass->color0_level : i < 8 ? pass->more[i - 1].level : 0;

		if (t == NULL) continue;
		gp->count++;
		pl->index = i;
		pl->format = i == 8 ? 261 : hakios_metal_texture_format(t);
		pl->width = hakios_metal_texture_width(t) >> level ? hakios_metal_texture_width(t) >> level : 1;
		pl->height = hakios_metal_texture_height(t) >> level ? hakios_metal_texture_height(t) >> level : 1;
		pl->bpp = i == 8 ? 1 : hakios_metal_texture_bytes_per_pixel(t);
		if (i < 8 && hakios_metal_texture_is_memoryless(t)) {
			snprintf(pl->note, sizeof(pl->note), "memoryless, not readable");
			continue;
		}
		if (hakios_metal_texture_type(t) != 2) {
			snprintf(pl->note, sizeof(pl->note), "texture type %u, not read", hakios_metal_texture_type(t));
			continue;
		}
		{
			hakios_metal_texture *from = t, *view = NULL;
			hakios_metal_texture *snap;

			if (i == 8) {
				view = hakios_metal_texture_new_view(t, 261, 2, 0, 1, 0, 1);
				if (view == NULL) {
					snprintf(pl->note, sizeof(pl->note), "no stencil view: %.60s", hakios_metal_error());
					continue;
				}
				from = view;
			}
			snap = hakios_metal_texture_new(device, 2, i == 8 ? 13 : pl->format, pl->width, pl->height, 3);
			if (snap == NULL) {
				snprintf(pl->note, sizeof(pl->note), "no snapshot texture: %.60s", hakios_metal_error());
			} else if (hakios_metal_cb_blit(cb, from, i == 8 ? 0 : level, 0, 0, pl->width, pl->height, snap, 0, 0, 0, pl->width, pl->height, 0) != 0) {
				snprintf(pl->note, sizeof(pl->note), "copy refused: %.70s", hakios_metal_error());
				hakios_metal_texture_free(snap);
			} else {
				pl->snap = snap;
			}
			if (view != NULL) hakios_metal_texture_free(view);
		}
	}
	hakios_metal_cb_skip_refused(cb, !hm_strict());
	return gp;
}

/* the log of one command buffer's recorded passes, once the GPU has them done */
static void
hm_gd_report(NSArray *passes, unsigned serial)
{
	pthread_mutex_lock(&hm_gd_lock);
	for (HMGlyphPass *gp in passes) {
		char names[160] = "";

		for (unsigned i = 0; i < sizeof(hm_gd_names) / sizeof(hm_gd_names[0]); i++) {
			if (gp->progs & (1u << i)) {
				strlcat(names, names[0] ? "+" : "", sizeof(names));
				strlcat(names, hm_gd_names[i], sizeof(names));
			}
		}
		if (hm_gd_lines_used + 1 > HM_GD_LINES) break;
		hm_print("gdump: cb%u p%u progs %s, %u planes (state at the end of the pass)\n", serial, gp->serial, names, gp->count);
		hm_gd_lines_used++;
		for (unsigned i = 0; i < gp->count; i++) {
			struct hm_gd_plane *pl = &gp->plane[i];
			char tag[48];

			snprintf(tag, sizeof(tag), "cb%u p%u %s%u", serial, gp->serial, pl->index == 8 ? "s" : "c", pl->index == 8 ? 8u : pl->index);
			if (pl->snap == NULL) {
				if (hm_gd_lines_used + 1 > HM_GD_LINES) break;
				hm_print("gdump: %s f%u %ux%u: %s\n", tag, pl->format, pl->width, pl->height, pl->note);
				hm_gd_lines_used++;
				continue;
			}
			if (hm_gd_lines_used + 16 > HM_GD_LINES) break;
			{
				const uint8_t *rows = hakios_metal_texture_contents(pl->snap);
				const uint64_t pitch = hakios_metal_texture_bytes_per_row(pl->snap);
				const unsigned bpp = hakios_metal_texture_bytes_per_pixel(pl->snap);
				const uint64_t size = pitch * pl->height;
				uint8_t *copy = rows != NULL && pitch >= (uint64_t)pl->width * bpp ? malloc(size) : NULL;

				if (copy == NULL) {
					hm_print("gdump: %s f%u %ux%u: snapshot not readable (rows %p pitch %llu)\n", tag, pl->format, pl->width, pl->height, (const void *)rows,
						 (unsigned long long)pitch);
					hm_gd_lines_used++;
					continue;
				}
				/* (the rows are write-combined memory: copied out once, then read from the heap) */
				memcpy(copy, rows, size);
				{
					struct gdump_plane p = {copy, pitch, pl->width, pl->height, bpp, pl->index == 8 ? 261u : pl->format, 0, pl->index == 8};

					p.channel = gdump_default_channel(p.format);
					gdump_digest(&p, tag, hm_gd_emit, NULL);
				}
				free(copy);
			}
		}
	}
	if (hm_gd_lines_used + 1 > HM_GD_LINES) {
		static int said;

		if (!said) hm_print("gdump: line budget spent (%u lines), no more\n", HM_GD_LINES);
		said = 1;
	}
	pthread_mutex_unlock(&hm_gd_lock);
}

static _Atomic unsigned hm_gd_buffers;   /* command buffers claimed by metal_glyphdump so far */

/* ---------------------------------------------------------------------------------------------------------------------------------
 * boot-arg metal_sdfdump=N (default 0: nothing is copied or logged): a bisect for the hero clock's streaks, in backboardd. The first N
 * passes of the render server that draw a glass_background_* program (not its _sdf_ analytic variant) are read back: the fragment
 * texture 4 (the SDF image the client made: distance in R, gradient in G and B, mask in A) is copied at the end of the pass by the 2D
 * engine and digested per channel (plugin/glyph_dump.h, "gdump: sd<N> ..." lines). The lines compare with metal_glyphdump's digests of
 * the same image in SpringBoard: the same pixels means the streaks come from the glass shader, different ones from the hand-off.
 * The value 3 (HM_SD_CHAIN) is not that bisect: it is the SDF's own chain (hm_sd3_pass below), and the glass draws are not read.
 * --------------------------------------------------------------------------------------------------------------------------------- */
static _Atomic unsigned hm_sd_claimed;   /* the passes claimed by metal_sdfdump so far */

static unsigned
hm_sd_budget(void)
{
	static unsigned n;
	static int known;

	if (!known) {
		n = strcmp(getprogname(), "backboardd") == 0 ? hm_boot_arg_uint("metal_sdfdump=") : 0;
		known = 1;
	}
	return n;
}

/* a pass of this encoder claims one of the budget's passes: its serial (1 and up), or 0 when the budget is spent */
static unsigned
hm_sd_claim(void)
{
	const unsigned n = atomic_fetch_add(&hm_sd_claimed, 1);

	return n < hm_sd_budget() ? n + 1 : 0;
}

/* the texture is copied out (2D engine, after the pass) and its digest logged once the GPU has it: TEX is the SDF image as the pass
 * sampled it (retained by the caller until this returns) */
static void
hm_sd_pass(HakiosMetalCommandBuffer *commandBuffer, unsigned serial, HakiosMetalTexture *tex)
{
	hakios_metal_texture *from = [tex hakiosTexture];
	const unsigned w = hakios_metal_texture_width(from), h = hakios_metal_texture_height(from);
	const unsigned format = hakios_metal_texture_format(from), bpp = hakios_metal_texture_bytes_per_pixel(from);
	hakios_metal_cb *cb = [commandBuffer hakiosCommandBuffer];
	hakios_metal_texture *snap;

	if (w == 0 || h == 0 || bpp == 0 || bpp > 16 || hakios_metal_texture_is_memoryless(from) || hakios_metal_texture_type(from) != 2) {
		hm_print("metal_sdfdump: sd%u sdf texture not read (%ux%u f%u, type %u)\n", serial, w, h, format, hakios_metal_texture_type(from));
		return;
	}
	hakios_metal_cb_skip_refused(cb, 1);
	snap = hakios_metal_texture_new([(HakiosMetalDevice *)[(id<MTLCommandBuffer>)commandBuffer device] hakiosDevice], 2, format, w, h, 3);
	if (snap == NULL) {
		hm_print("metal_sdfdump: sd%u no snapshot texture: %.60s\n", serial, hakios_metal_error());
	} else if (hakios_metal_cb_blit(cb, from, 0, 0, 0, w, h, snap, 0, 0, 0, w, h, 0) != 0) {
		hm_print("metal_sdfdump: sd%u copy refused: %.70s\n", serial, hakios_metal_error());
		hakios_metal_texture_free(snap);
		snap = NULL;
	}
	hakios_metal_cb_skip_refused(cb, !hm_strict());
	if (snap == NULL) return;
	[(id<MTLCommandBuffer>)commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> done) {   /* (the block owns SNAP) */
		(void)done;
		const uint8_t *rows = hakios_metal_texture_contents(snap);
		const uint64_t pitch = hakios_metal_texture_bytes_per_row(snap);
		const uint64_t size = pitch * h;
		uint8_t *copy = rows != NULL && pitch >= (uint64_t)w * bpp ? malloc(size) : NULL;

		pthread_mutex_lock(&hm_gd_lock);
		if (copy == NULL) {
			hm_print("metal_sdfdump: sd%u snapshot not readable (rows %p pitch %llu)\n", serial, (const void *)rows, (unsigned long long)pitch);
		} else if (hm_gd_lines_used + 4 * (1 + GDUMP_ROWS + 2 + 1) > HM_GD_LINES) {
			hm_print("metal_sdfdump: sd%u not logged: the line budget is spent\n", serial);
		} else {
			char tag[32];

			memcpy(copy, rows, size);
			hm_print("metal_sdfdump: sd%u sdf texture %ux%u f%u bpp %u pitch %llu, channels 0..3 follow\n", serial, w, h, format, bpp,
				 (unsigned long long)pitch);
			hm_gd_lines_used++;
			for (unsigned c = 0; c < 4; c++) {
				struct gdump_plane p = {copy, pitch, w, h, bpp, format, c, 0};

				snprintf(tag, sizeof(tag), "sd%u ch%u", serial, c);
				gdump_digest(&p, tag, hm_gd_emit, NULL);
			}
		}
		pthread_mutex_unlock(&hm_gd_lock);
		free(copy);
		hakios_metal_texture_free(snap);
	}];
}

/* ---------------------------------------------------------------------------------------------------------------------------------
 * metal_sdfdump, value 3 (the SDF chain, in backboardd): the first command buffer that draws a candidate pipeline owns the record.
 * A candidate is a program whose name has _sdf_ or one of the blur or downsample passes that write the 832x1248 f115 SDF image in
 * the log (downsample_blur_vert, downsample_8/4, variable_blur_, single_pass_blur, narrow_blur). Its first HM_SD3_PASSES passes that
 * draw a candidate are read back at their end: colour attachment 0 (resolved first when it resolves), digested per channel with the
 * gdump helpers ("gdump: sd3 p<N> ch<C> ..."). Each pass logs its target, then per recorded draw its program, primitive, viewport,
 * scissor, the fragment textures' sizes, formats and pitches, and the first 64 bytes of fragment buffer 0 as words and as floats.
 * Owner identity is the command buffer's address: a later buffer at the same address would count as the owner.
 * --------------------------------------------------------------------------------------------------------------------------------- */
#define HM_SD_CHAIN 3            /* metal_sdfdump's value that selects this record (the glass draws of =1 and =2 are not logged) */
static _Atomic(void *) hm_sd3_owner;     /* the command buffer that owns the record: the first to draw a candidate; NULL before that */
static _Atomic unsigned hm_sd3_claimed;  /* the passes of the owner claimed so far */
#define HM_SD3_WRITES 8          /* SDF producers claimed: one per distinct (program, target size, scissor), see hm_sd3_claim_sdf */
static _Atomic(void *) hm_sd3_sdf;       /* the texture the last glass_background_ draw sampled as fragment texture 4 (compared only) */
static _Atomic unsigned hm_sd3_seen;     /* "the glass samples" lines logged */
struct hm_sd3_key {
	char prog[96];
	unsigned w, h;
	struct hakios_metal_scissor sc;
};
static struct hm_sd3_key hm_sd3_keys[HM_SD3_WRITES];   /* the SDF producers claimed so far, in claim order */
static unsigned hm_sd3_nkeys;                          /* ...and how many (under hm_sd3_lock) */
static pthread_mutex_t hm_sd3_lock = PTHREAD_MUTEX_INITIALIZER;

static BOOL
hm_sd3_candidate(const char *name)
{
	static const char *const names[] = {"_sdf_", "downsample_blur_vert", "downsample_8", "downsample_4", "variable_blur_", "single_pass_blur",
					    "narrow_blur"};

	if (name == NULL) return NO;
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strstr(name, names[i]) != NULL) return YES;
	}
	return NO;
}

/* the serial (1 and up) of a pass of command buffer CB in the record, or 0: CB is not the owner, or the record's passes are spent */
static unsigned
hm_sd3_claim(void *cb)
{
	void *owner = NULL;
	unsigned n;

	if (!atomic_compare_exchange_strong(&hm_sd3_owner, &owner, cb) && owner != cb) return 0;
	if (atomic_load(&hm_sd3_claimed) >= HM_SD3_PASSES) return 0;
	n = atomic_fetch_add(&hm_sd3_claimed, 1);
	return n < HM_SD3_PASSES ? n + 1 : 0;
}

static BOOL
hm_sd3_samekey(const struct hm_sd3_key *a, const struct hm_sd3_key *b)
{
	return strcmp(a->prog, b->prog) == 0 && a->w == b->w && a->h == b->h && a->sc.x == b->sc.x && a->sc.y == b->sc.y &&
	       a->sc.width == b->sc.width && a->sc.height == b->sc.height;
}

/* the serial (HM_SD3_PASSES + 1 and up) of a pass that draws into the glass's SDF texture: one per distinct (program, target size,
 * scissor), as the SDF is drawn again and again with the same state; 0 for a key claimed already, or when HM_SD3_WRITES keys are */
static unsigned
hm_sd3_claim_sdf(const char *name, unsigned w, unsigned h, const struct hakios_metal_scissor *sc)
{
	struct hm_sd3_key k;
	unsigned i, serial = 0;

	memset(&k, 0, sizeof(k));
	strlcpy(k.prog, name != NULL ? name : "?", sizeof(k.prog));
	k.w = w, k.h = h, k.sc = *sc;
	pthread_mutex_lock(&hm_sd3_lock);
	for (i = 0; i < hm_sd3_nkeys; i++) {
		if (hm_sd3_samekey(&hm_sd3_keys[i], &k)) break;
	}
	if (i == hm_sd3_nkeys && hm_sd3_nkeys < HM_SD3_WRITES) {
		hm_sd3_keys[hm_sd3_nkeys++] = k;
		serial = HM_SD3_PASSES + hm_sd3_nkeys;
	}
	pthread_mutex_unlock(&hm_sd3_lock);
	return serial;
}

/* a glass_background_ draw sampled TEX as its SDF (fragment texture 4): later passes drawing into TEX are its producer */
static void
hm_sd3_glass(const char *name, hakios_metal_texture *tex)
{
	if (name == NULL || tex == NULL || strstr(name, "glass_background_") == NULL || strstr(name, "_sdf_") != NULL) return;
	if (atomic_exchange(&hm_sd3_sdf, (void *)tex) != (void *)tex && atomic_fetch_add(&hm_sd3_seen, 1) < 8) {
		hm_print("metal_sdfdump: sd3 the glass samples %p %ux%u f%u levels %u as its sdf (%s)\n", (void *)tex, hakios_metal_texture_width(tex),
			 hakios_metal_texture_height(tex), hakios_metal_texture_format(tex), hakios_metal_texture_levels(tex), name);
	}
}

/* a candidate draw of a claimed pass: its state now (the constants are copied now, the buffer is the CPU's to change later) */
static void
hm_sd3_note(struct hm_sd3_pass *rec, const char *name, const struct hakios_metal_viewport *vp, const struct hakios_metal_scissor *sc,
	    unsigned primitive, unsigned count, unsigned instances, hakios_metal_texture *const *tex, unsigned texHighest, const uint8_t *consts,
	    uint64_t constLen)
{
	const unsigned i = rec->matched++;
	struct hm_sd3_draw *d;

	if (i >= HM_SD3_DRAWS) return;
	d = &rec->d[i];
	memset(d, 0, sizeof(*d));
	strlcpy(d->prog, name != NULL ? name : "?", sizeof(d->prog));
	d->primitive = primitive;
	d->count = count;
	d->instances = instances;
	d->vp = *vp;
	d->sc = *sc;
	d->texs = texHighest < HM_SD3_TEXS ? texHighest : HM_SD3_TEXS;
	for (unsigned t = 0; t < d->texs; t++) {
		if (tex[t] == NULL) continue;
		d->tf[t] = hakios_metal_texture_format(tex[t]);
		d->tw[t] = hakios_metal_texture_width(tex[t]);
		d->th[t] = hakios_metal_texture_height(tex[t]);
		d->tp[t] = hakios_metal_texture_bytes_per_row(tex[t]);
	}
	d->constLen = constLen < sizeof(d->consts) ? (unsigned)constLen : (unsigned)sizeof(d->consts);
	if (consts != NULL) memcpy(d->consts, consts, d->constLen);
}

/* the lines of one pass (hm_sd3_pass): its header, four per recorded draw, the target's digests and rows; with an input (an SDF
 * producer's fragment texture 3), its header, digests and rows too */
#define HM_SD3_LINES(recorded, input) \
	(1u + 4u * (recorded) + 4u * (1u + GDUMP_ROWS + 2u + 1u) + 3u + ((input) ? 1u + 4u * (1u + GDUMP_ROWS + 2u + 1u) + 4u : 0u))
#define HM_SD3_ROW 96            /* texels of a row dumped, one character each */

/* the column of the area (X0, Y0, W x H) of P with the most texels over 0 in its alpha (the mask, the lit texels); the first on a tie */
static unsigned
hm_sd3_litcol(const struct gdump_plane *p, unsigned x0, unsigned y0, unsigned w, unsigned h)
{
	struct gdump_plane a = *p;
	unsigned best = x0, bestN = 0;

	a.channel = 3;
	for (unsigned x = x0; x < x0 + w; x++) {
		unsigned n = 0;

		for (unsigned y = y0; y < y0 + h; y++) n += gdump_texel(&a, x, y) > 0;
		if (n > bestN) best = x, bestN = n;
	}
	return best;
}

/* one row of P's channel (P->channel) through the area's row Y (the area is W wide from X0): HM_SD3_ROW texels at most, one character
 * each, the window holding the lit column LIT, its range over the window. Logged as "gdump: sd3 p<serial> <what> ch<C> row ..." */
static void
hm_sd3_row(const struct gdump_plane *p, unsigned serial, const char *what, unsigned x0, unsigned w, unsigned y, unsigned lit)
{
	const unsigned n = w < HM_SD3_ROW ? w : HM_SD3_ROW;
	unsigned from = lit >= x0 + n / 2 ? lit - n / 2 : x0;
	float lo = INFINITY, hi = -INFINITY;
	char cells[HM_SD3_ROW + 1], line[256];

	if (from + n > x0 + w) from = x0 + w - n;
	for (unsigned i = 0; i < n; i++) {
		const float v = gdump_texel(p, from + i, y);

		if (isnan(v)) continue;
		if (v < lo) lo = v;
		if (v > hi) hi = v;
	}
	if (lo > hi) lo = hi = 0;
	for (unsigned i = 0; i < n; i++) cells[i] = gdump_glyph(gdump_texel(p, from + i, y), lo, hi, 0);
	cells[n] = '\0';
	snprintf(line, sizeof(line), "gdump: sd3 p%u %s ch%u row y%u x%u-%u range %g..%g: %s", serial, what, p->channel, y, from, from + n - 1,
		 (double)lo, (double)hi, cells);
	hm_gd_emit(NULL, line);
}

/* a linear copy of LEVEL of FROM (w x h), recorded into the command buffer after the pass: NULL when refused (the log says why) */
static hakios_metal_texture *
hm_sd3_copy(HakiosMetalCommandBuffer *commandBuffer, hakios_metal_texture *from, unsigned level, unsigned w, unsigned h, unsigned serial,
	    const char *what)
{
	const unsigned format = hakios_metal_texture_format(from);
	hakios_metal_cb *cb = [commandBuffer hakiosCommandBuffer];
	hakios_metal_texture *snap;

	hakios_metal_cb_skip_refused(cb, 1);
	snap = hakios_metal_texture_new([(HakiosMetalDevice *)[(id<MTLCommandBuffer>)commandBuffer device] hakiosDevice], 2, format, w, h, 3);
	if (snap == NULL) {
		hm_print("metal_sdfdump: sd3 p%u %s no snapshot texture: %.60s\n", serial, what, hakios_metal_error());
	} else if (hakios_metal_cb_blit(cb, from, level, 0, 0, w, h, snap, 0, 0, 0, w, h, 0) != 0) {
		hm_print("metal_sdfdump: sd3 p%u %s copy refused: %.70s\n", serial, what, hakios_metal_error());
		hakios_metal_texture_free(snap);
		snap = NULL;
	}
	hakios_metal_cb_skip_refused(cb, !hm_strict());
	return snap;
}

/* the record of one pass, read back once the GPU has the target: REC is copied (the encoder's is cleared at its end). INPUT is an SDF
 * producer's fragment texture 3 (NULL for the other passes): its raw bytes (B G R A as stored, unorm) are read back as well */
static void
hm_sd3_pass(HakiosMetalCommandBuffer *commandBuffer, const struct hm_sd3_pass *rec, hakios_metal_texture *from, unsigned level,
	    hakios_metal_texture *input)
{
	/* (the size of LEVEL, the one drawn into: the downsample chains draw into the smaller levels) */
	const unsigned w = hakios_metal_texture_width(from) >> level ? hakios_metal_texture_width(from) >> level : 1;
	const unsigned h = hakios_metal_texture_height(from) >> level ? hakios_metal_texture_height(from) >> level : 1;
	const unsigned format = hakios_metal_texture_format(from), bpp = hakios_metal_texture_bytes_per_pixel(from);
	const unsigned iw = input != NULL ? hakios_metal_texture_width(input) : 0, ih = input != NULL ? hakios_metal_texture_height(input) : 0;
	const unsigned ifmt = input != NULL ? hakios_metal_texture_format(input) : 0;
	struct hm_sd3_pass copy = *rec;
	hakios_metal_texture *snap, *snapIn = NULL;

	if (w == 0 || h == 0 || bpp == 0 || bpp > 16 || hakios_metal_texture_is_memoryless(from) || hakios_metal_texture_type(from) != 2) {
		hm_print("metal_sdfdump: sd3 p%u target not read (%ux%u f%u, type %u)\n", rec->serial, w, h, format, hakios_metal_texture_type(from));
		return;
	}
	if (input != NULL && (iw == 0 || ih == 0 || hakios_metal_texture_bytes_per_pixel(input) != 4 || hakios_metal_texture_is_memoryless(input) ||
			      hakios_metal_texture_type(input) != 2)) {
		hm_print("metal_sdfdump: sd3 p%u input not read (%ux%u f%u bpp %u)\n", rec->serial, iw, ih, ifmt,
			 hakios_metal_texture_bytes_per_pixel(input));
		input = NULL;
	}
	snap = hm_sd3_copy(commandBuffer, from, level, w, h, rec->serial, "target");
	if (snap == NULL) return;
	if (input != NULL) snapIn = hm_sd3_copy(commandBuffer, input, 0, iw, ih, rec->serial, "input");
	[(id<MTLCommandBuffer>)commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> done) {   /* (the block owns SNAP and SNAPIN) */
		(void)done;
		const uint8_t *rows = hakios_metal_texture_contents(snap);
		const uint64_t pitch = hakios_metal_texture_bytes_per_row(snap);
		const uint64_t size = pitch * h;
		uint8_t *bytes = rows != NULL && pitch >= (uint64_t)w * bpp ? malloc(size) : NULL;
		const unsigned recorded = copy.matched < HM_SD3_DRAWS ? copy.matched : HM_SD3_DRAWS;
		const uint8_t *inRows = snapIn != NULL ? hakios_metal_texture_contents(snapIn) : NULL;
		const uint64_t inPitch = snapIn != NULL ? hakios_metal_texture_bytes_per_row(snapIn) : 0;
		uint8_t *inBytes = inRows != NULL && inPitch >= (uint64_t)iw * 4 ? malloc(inPitch * ih) : NULL;

		pthread_mutex_lock(&hm_gd_lock);
		if (bytes == NULL) {
			hm_print("metal_sdfdump: sd3 p%u snapshot not readable (rows %p pitch %llu)\n", copy.serial, (const void *)rows,
				 (unsigned long long)pitch);
		} else if (hm_gd_lines_used + HM_SD3_LINES(recorded, snapIn != NULL) > HM_GD_LINES) {
			hm_print("metal_sdfdump: sd3 p%u not logged: the line budget is spent\n", copy.serial);
		} else {
			char line[512];
			struct gdump_plane tp = {bytes, pitch, w, h, bpp, format, 3, 0};
			unsigned ax0 = 0, ay0 = 0, aw = w, ah = h;

			memcpy(bytes, rows, size);
			hm_print("metal_sdfdump: sd3 p%u target c0 f%u %ux%u bpp %u pitch %llu level %u%s, %u draws matched, %u recorded\n", copy.serial,
				 format, w, h, bpp, (unsigned long long)pitch, level, copy.serial > HM_SD3_PASSES ? " (the glass's sdf)" : "", copy.matched,
				 recorded);
			hm_gd_lines_used++;
			for (unsigned i = 0; i < recorded; i++) {
				const struct hm_sd3_draw *d = &copy.d[i];
				uint32_t words[16];
				float floats[16];
				int n;

				memcpy(words, d->consts, sizeof(words));
				memcpy(floats, d->consts, sizeof(floats));
				snprintf(line, sizeof(line), "metal_sdfdump: sd3 p%u d%u %s prim %u count %u inst %u vp %g,%g %gx%g z %g..%g scissor %u,%u %ux%u",
					 copy.serial, i, d->prog, d->primitive, d->count, d->instances, d->vp.x, d->vp.y, d->vp.width, d->vp.height, d->vp.znear,
					 d->vp.zfar, d->sc.x, d->sc.y, d->sc.width, d->sc.height);
				hm_print("%s\n", line);
				n = snprintf(line, sizeof(line), "metal_sdfdump: sd3 p%u d%u textures", copy.serial, i);
				for (unsigned t = 0; t < d->texs && n > 0 && (size_t)n < sizeof(line); t++) {
					if (d->tf[t] == 0) continue;
					n += snprintf(line + n, sizeof(line) - n, " t%u f%u %ux%u pitch %llu", t, d->tf[t], d->tw[t], d->th[t],
						      (unsigned long long)d->tp[t]);
				}
				hm_print("%s\n", line);
				n = snprintf(line, sizeof(line), "metal_sdfdump: sd3 p%u d%u fs0 len %u words:", copy.serial, i, d->constLen);
				for (unsigned k = 0; k < 16 && (size_t)n < sizeof(line); k++) n += snprintf(line + n, sizeof(line) - n, " %08x", words[k]);
				hm_print("%s\n", line);
				n = snprintf(line, sizeof(line), "metal_sdfdump: sd3 p%u d%u fs0 floats:", copy.serial, i);
				for (unsigned k = 0; k < 16 && (size_t)n < sizeof(line); k++) n += snprintf(line + n, sizeof(line) - n, " %.6g", (double)floats[k]);
				hm_print("%s\n", line);
				hm_gd_lines_used += 4;
			}
			for (unsigned c = 0; c < 4; c++) {
				char tag[32];

				snprintf(tag, sizeof(tag), "sd3 p%u ch%u", copy.serial, c);
				tp.channel = c;
				gdump_digest(&tp, tag, hm_gd_emit, NULL);
			}
			/* the rows through the middle of the target's area: the scissor of the first recorded draw, else the whole target */
			if (recorded > 0 && copy.d[0].sc.width > 0 && copy.d[0].sc.height > 0 && copy.d[0].sc.x < w && copy.d[0].sc.y < h) {
				ax0 = copy.d[0].sc.x, ay0 = copy.d[0].sc.y;
				aw = copy.d[0].sc.width < w - ax0 ? copy.d[0].sc.width : w - ax0;
				ah = copy.d[0].sc.height < h - ay0 ? copy.d[0].sc.height : h - ay0;
			}
			{
				const unsigned lit = hm_sd3_litcol(&tp, ax0, ay0, aw, ah);

				for (unsigned c = 0; c < 3; c++) {
					struct gdump_plane q = tp;

					q.channel = c;
					hm_sd3_row(&q, copy.serial, "target", ax0, aw, ay0 + ah / 2, lit);
				}
			}
			if (inBytes == NULL && snapIn != NULL) {
				hm_print("metal_sdfdump: sd3 p%u input snapshot not readable (rows %p pitch %llu)\n", copy.serial, (const void *)inRows,
					 (unsigned long long)inPitch);
			} else if (inBytes != NULL) {
				struct gdump_plane ip = {inBytes, inPitch, iw, ih, 4, 0, 3, 0};   /* format 0: the raw bytes, unorm, no channel order */
				unsigned ilit;

				memcpy(inBytes, inRows, inPitch * ih);
				hm_print("metal_sdfdump: sd3 p%u input (fragment texture 3, raw bytes B G R A as stored, unorm) f%u %ux%u bpp 4 pitch %llu, "
					 "channels 0..3 follow\n", copy.serial, ifmt, iw, ih, (unsigned long long)inPitch);
				hm_gd_lines_used++;
				for (unsigned c = 0; c < 4; c++) {
					char tag[32];

					ip.channel = c;
					snprintf(tag, sizeof(tag), "sd3 p%u in ch%u", copy.serial, c);
					gdump_digest(&ip, tag, hm_gd_emit, NULL);
				}
				ilit = hm_sd3_litcol(&ip, 0, 0, iw, ih);
				for (unsigned c = 0; c < 4; c++) {
					struct gdump_plane q = ip;

					q.channel = c;
					hm_sd3_row(&q, copy.serial, "input", 0, iw, ih / 2, ilit);
				}
			}
		}
		pthread_mutex_unlock(&hm_gd_lock);
		free(bytes);
		free(inBytes);
		hakios_metal_texture_free(snap);
		if (snapIn != NULL) hakios_metal_texture_free(snapIn);
	}];
}

@implementation HakiosMetalCommandBuffer

/* LENGTH bytes copied into this buffer's arena: the arena, and where in it at *OFFSET; nil for more than an arena holds
 * (the caller makes a buffer of its own then) */
- (HakiosMetalBuffer *)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	const NSUInteger room = (length + HM_ARENA_ALIGN - 1) & ~(NSUInteger)(HM_ARENA_ALIGN - 1);
	HakiosMetalBuffer *arena;

	if (length == 0 || room > HM_ARENA_BYTES) return nil;
	@synchronized (self) {
		arena = [_arenas lastObject];
		if (arena == nil || _arenaUsed + room > HM_ARENA_BYTES) {
			arena = hm_arena_take([self device]);
			if (arena == nil) return nil;
			if (_arenas == nil) _arenas = [[NSMutableArray alloc] init];
			[_arenas addObject:arena];
			[arena release];
			_arenaUsed = 0;
		}
		*offset = _arenaUsed;
		_arenaUsed += room;
	}
	memcpy((uint8_t *)[arena contents] + *offset, bytes, length);
	return arena;
}

/* _MTLCommandBuffer declares conformance to nothing, and MPSCommandBufferImageCache tests conformsToProtocol: before it
 * asks the buffer anything else; a NO there ended mediaserverd 59 times. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandBuffer), "MTLCommandBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue
{
	if (hm_ws_qos_on() && hm_window_server()) {
		/* (metal_wsqos) the window server's threads that make command buffers, raised once each (as upstream 0988e7a3) */
		static __thread BOOL qosSet;
		if (!qosSet) {
			qosSet = YES;
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		}
	}
	/* what IOGPUMetalCommandBuffer sends to super. THIS CALL BLOCKS when the queue's semaphore is empty, so by the
	 * time it returns a slot is held and owed (see -hakiosPaySlot) */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_cb = hakios_metal_cb_new([queue hakiosQueue]);
	_createdAt = hm_stamps_on() ? hm_now() : 0.0;
	if (hm_spike_on()) {
		_madePipeNs = __atomic_load_n(&hm_pipe_ns, __ATOMIC_RELAXED);
		_madeShadows = __atomic_load_n(&hm_shadow_copies, __ATOMIC_RELAXED);
	}
	if (_cb != NULL) {
		hakios_metal_cb_skip_refused(_cb, !hm_strict());
		hakios_metal_cb_set_profile(_cb, hm_fps_on());
		hakios_metal_cb_set_gmem(_cb, hm_gmem_on() || hm_gmem_draws() != 0);
		HM_ONCE("gmem: tiled passes %s; metal_gmem_draws=%u (a pass lighter than half that goes to sysmem); hardware binning (VSC, tiles skip draws "
			"they miss) %s (metal_gmem_binning=1 turns it on, 2 bins corner passes too)\n", (hm_gmem_on() || hm_gmem_draws() != 0) ? "on" : "off", hm_gmem_draws(),
			hm_binning_level() >= 2 ? "on, corner passes too" : hm_binning_level() == 1 ? "on" : "off");
		hakios_metal_cb_set_gmem_min_draws(_cb, hm_gmem_draws());
		hakios_metal_cb_set_gmem_skip_empty(_cb, hm_gmem_skip_empty());
		hakios_metal_cb_set_gmem_binning(_cb, (int)hm_binning_level());
		hakios_metal_cb_set_pass_sync(_cb, hm_pass_sync());
		hakios_metal_cb_set_fetch_barrier(_cb, (int)hm_fetch_barrier());
		hakios_metal_cb_set_gmem_tile_wfi(_cb, (int)hm_gmem_tile_wfi());
		{
			static int glassTold;   /* boot-args metal_glass_lod=Q (quarters of a mip level coarser; 4 = one more downsample level) and metal_glass_nearmip=1 */

			if (!glassTold) {
				char args[1024] = {0};
				size_t size = sizeof(args) - 1;
				const char *at;
				int lod = 0;    /* off by default: see hm_rt8_mode (black glass backdrop with metal_glass_lod=4 + metal_rt8=2) */

				glassTold = 1;
				if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_glass_lod=")) != NULL) lod = atoi(at + strlen("metal_glass_lod="));
				hakios_metal_set_glass(lod < 0 ? 0 : lod > 12 ? 12 : lod, hm_boot_arg_set("metal_glass_nearmip=1"));
				hm_print("glass: metal_glass_lod=%d quarter levels, metal_glass_nearmip=%d\n", lod, hm_boot_arg_set("metal_glass_nearmip=1") ? 1 : 0);
			}
		}
		if (hm_overlap() != 0 && ![queue hakiosDeferring]) hakios_metal_cb_set_overlap(_cb, (int)hm_overlap());
		{
			/* boot-arg metal_gmem_clear2d=0|1 (default 1 since 2026-12-09): an attachment a pass only clears is left out of its
			 * tiles' loads and cleared once by the 2D engine (less GPU work). Its black area at an application's launch and in the
			 * app switcher was backboardd drawing into the surface still on the panel, which the kernel's gpu_scanout_wait=2 now
			 * holds back (run 152109: no glitch by eye with clear2d on). metal_gmem_clear2d=0: cleared in the tiles, as before. */
			static int clear2d = -1;

			if (clear2d < 0) {
				clear2d = hm_boot_arg_set("metal_gmem_clear2d=0") ? 0 : 1;
				hm_print("gmem: metal_gmem_clear2d=%d (attachments a pass only clears are left out of its tiles and cleared by the 2D engine)\n", clear2d);
			}
			hakios_metal_cb_set_gmem_clear2d(_cb, clear2d);
		}
		/* boot-arg metal_msaa=2|4: multisample passes in GMEM, their resolves done by the tiles (hm_msaa_max) */
		hakios_metal_cb_set_msaa(_cb, hm_msaa_max() > 1);
		hakios_metal_cb_set_full_state(_cb, hm_full_state());
		hakios_metal_cb_set_dirty_groups(_cb, hm_dirty_groups());
		hakios_metal_cb_set_null_fs_textures(_cb, (hm_gmem_off() & 32) != 0);   /* 32: no texture reads, to time the shaders alone */
		hakios_metal_cb_set_gmem_off(_cb, hm_gmem_off());
		hakios_metal_cb_set_gmem_tuned(_cb, (hm_gmem_off() & 8) == 0);   /* metal_gmem_off's 8: GMEM wherever a pass can have it */
		{
			static unsigned drawTimeCount;
			const unsigned every = hm_draw_time_every();
			const BOOL sample = every != 0 && (++drawTimeCount % every) == 0;

			hakios_metal_cb_set_profile_draws(_cb, hm_fps_draws_explicit() || sample);
			hakios_metal_cb_set_bin_draw_time(_cb, sample);
		}
	}
	_owesSlot = YES;
	return self;
}

/*
 * Give the queue's slot back, exactly once: at completion, which is when Metal's own drivers give it back, or at
 * -dealloc for a buffer that was never committed. Apple's own "this buffer still owes a signal" flag is cleared at the
 * same time, so that its bookkeeping and this one cannot disagree about a debt that has been settled.
 */
- (void)hakiosPaySlot
{
	static Ivar flag;
	static BOOL looked;
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	if (!looked) {
		looked = YES;
		flag = hm_ivar("_MTLCommandBuffer", "_needsCommandBufferSemaphoreSignal");
	}
	if (flag != NULL) {
		*(unsigned char *)((char *)self + ivar_getOffset(flag)) = 0;
	}
	semaphore = hm_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	[self hakiosPaySlot];
	if (_cb != NULL) {
		hakios_metal_cb_free(_cb);   /* one in flight is waited for inside; one completed is not */
	}
	/* (its GPU work is over now: the arenas may be written again) */
	if (_arenas != nil) hm_arenas_give(_arenas);
	[_arenas release];
	[_glyphPasses release];   /* metal_glyphdump: its snapshots (the completed handler's block held the array until it ran) */
	[_scheduled release];
	[_completed release];
	[_signals release];
	[_turned release];
	[_shadowRoots release];
	[_waits release];
	if (_sent != NULL) {
		dispatch_release(_sent);
	}
	if (_schedSem != NULL) dispatch_release(_schedSem);
	[_error release];
	[_queue release];
	[super dealloc];
}

- (hakios_metal_cb *)hakiosCommandBuffer { return _cb; }

- (id)device               { return [_queue device]; }
- (id)commandQueue         { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }

/* Metal's own numbers, which hakios_metal_status copies: not enqueued 0, enqueued 1, committed 2, scheduled 3,
 * completed 4, error 5 */
- (MTLCommandBufferStatus)status { return (MTLCommandBufferStatus)hakios_metal_cb_status(_cb); }

/* The status and the sentence are read before the lock is taken: with deferred recording they wait for the commit
 * still queued on the recording thread, and a commit that fails there completes the buffer on that thread, where
 * hakiosCompletedNow asks for this error -- under the lock, which this thread would be holding while it waited. */
- (NSError *)error
{
	NSString *why = nil;
	BOOL failed = hakios_metal_cb_status(_cb) == HAKIOS_METAL_ERROR;

	if (failed) {
		why = [NSString stringWithUTF8String:hakios_metal_cb_error(_cb)];
	}
	@synchronized (self) {
		if (_error == nil && failed) {
			_error = [[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
						  userInfo:@{ NSLocalizedDescriptionKey: why != nil ? why : @"(no reason recorded)" }] retain];
		}
		return _error;
	}
}

/* no logs: the kernels this plug-in runs have no logging to collect; said once rather than answered nil quietly */
- (id)logs
{
	HM_ONCE("a command buffer's logs were asked for; there is no shader logging here, and nil is answered\n");
	return nil;
}

/* The times Metal reports: the start is when the work was committed (host clock), the end that plus what the GPU
 * says it took (hakios_metal_cb_gpu_nanoseconds: commit to fence). The kernel's times are the same two numbers --
 * there is no separate kernel scheduler clock to read on this port. */
/* (the window server's MetalContext::flush reads these: when the commit was not stamped, taken at the first look, back from now by
 * what the GPU spent, so that End - Start is still the GPU's time) */
- (CFTimeInterval)GPUStartTime
{
	if (_committedAt == 0.0 && _committed) {
		_committedAt = hm_now() - (double)hakios_metal_cb_gpu_nanoseconds(_cb) / 1e9;
	}
	return _committedAt;
}
- (double)hakiosCreatedAt         { return _createdAt; }
/* (metal_spike: see hm_spike_on) */
- (void)hakiosSpikeAt:(double)now
{
	static unsigned said;
	const double encode = _committedAt - _createdAt, total = now - _createdAt;
	unsigned passes = 0, gmem = 0;
	double h[13];

	if (_createdAt == 0.0 || _committedAt == 0.0 || total <= 0.0166 || __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) >= 800) return;
	hakios_metal_cb_counts(_cb, &passes, NULL, NULL, NULL, NULL);
	hakios_metal_cb_gmem_counts(_cb, &gmem, NULL);
	if (!hakios_metal_cb_path(_cb, h)) h[3] = h[5] = h[6] = h[8] = -1.0;   /* (the kernel's times: only for a commit to completion over 16.6 ms) */
	hm_print("SPIKE %.1f at %.3f s: compile %.1f encode %.1f submit %.1f klock %.1f queued %.1f gpu %.1f wake %.1f gmem %u sysmem %u cpucopy %u\n",
		 total * 1e3, now, (double)(_committedPipeNs - _madePipeNs) / 1e6, encode * 1e3, h[2], h[3], h[5], h[6], h[8], gmem, passes - gmem,
		 _committedShadows - _madeShadows);
}
- (CFTimeInterval)GPUEndTime      { return [self GPUStartTime] + (double)hakios_metal_cb_gpu_nanoseconds(_cb) / 1e9; }
- (CFTimeInterval)kernelStartTime { return [self GPUStartTime]; }
- (CFTimeInterval)kernelEndTime   { return [self GPUEndTime]; }

/* --- the encoders --- */

- (id)computeCommandEncoder
{
	return [[[HakiosMetalComputeCommandEncoder alloc] initWithHakiosCommandBuffer:self] autorelease];
}

/* serial and concurrent dispatch are the same thing on one ring that runs a buffer's commands in order */
- (id)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
	(void)type;
	return [self computeCommandEncoder];
}

- (id)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor
{
	(void)descriptor;   /* its sample buffer attachments name counters this GPU does not publish */
	return [self computeCommandEncoder];
}

- (id)blitCommandEncoder
{
	return [[[HakiosMetalBlitCommandEncoder alloc] initWithHakiosCommandBuffer:self] autorelease];
}

- (id)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor
{
	(void)descriptor;
	return [self blitCommandEncoder];
}

/*
 * The pass descriptor, read in full and once: colour attachment 0 (texture, load action, store action, clear colour)
 * becomes hakios-metal's render pass, and everything else the descriptor can carry is either harmless here or refused by
 * name. Metal reads none of it on this road (IOGPUMetalRenderCommandEncoder's init drops the descriptor), and the one
 * place Metal does look is -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], which asserts conformance to
 * MTLTextureImplementation -- declared by HakiosMetalTexture at +load for exactly this. NO: *why says what, and the pass
 * is not begun.
 */
/* A colour attachment's store action as the core takes it, and its resolve. MultisampleResolve (2) resolves and keeps
 * nothing of the samples (DontCare), StoreAndMultisampleResolve (3) keeps them too (Store); Unknown (4) is a Store until
 * -setColorStoreAction: decides. The resolve itself is a copy of the samples into RESOLVE at the end of the pass
 * (-endEncoding, hakios_metal_cb_blit reading SAMPLES a pixel): a texture of one sample, the attachment's size. */
static BOOL
hm_store_of(MTLRenderPassColorAttachmentDescriptor *c, NSUInteger i, unsigned *store, char *why, size_t size)
{
	MTLStoreAction a = [c storeAction];
	id<MTLTexture> r = [c resolveTexture], t = [c texture];
	BOOL resolves = a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve;

	if (r != nil || resolves) {
		if (r == nil || ![r isKindOfClass:[HakiosMetalTexture class]] || [r sampleCount] != 1 || [t sampleCount] < 2 ||
		    [c resolveSlice] != 0 || [c resolveDepthPlane] != 0 || [r width] != [t width] || [r height] != [t height]) {
			snprintf(why, size, "colour attachment %lu asks for a resolve (store action %lu) %s; a multisample attachment resolved into a "
				 "texture of this device of one sample, its size, one slice, is what is served", (unsigned long)i, (unsigned long)a,
				 r == nil ? "with no resolveTexture" : "of an attachment or into a texture that does not fit");
			return NO;
		}
	}
	*store = a == MTLStoreActionMultisampleResolve ? (unsigned)MTLStoreActionDontCare
	       : a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)a;
	return YES;
}

static BOOL
hm_read_render_pass(MTLRenderPassDescriptor *d, struct hakios_metal_render_pass *pass, HakiosMetalTexture **texture, char *why, size_t size)
{
	MTLRenderPassColorAttachmentDescriptor *c0;
	id t0, depth, stencil;
	MTLClearColor clear;

	memset(pass, 0, sizeof(*pass));
	*texture = nil;
	if (d == nil || ![d isKindOfClass:[MTLRenderPassDescriptor class]]) {
		snprintf(why, size, "the pass descriptor is %s, not an MTLRenderPassDescriptor", d != nil ? class_getName(object_getClass(d)) : "nil");
		return NO;
	}
	c0 = [[d colorAttachments] objectAtIndexedSubscript:0];
	t0 = c0 != nil ? [c0 texture] : nil;   /* nil: a pass of depth alone, or one whose first target is a later index */
	/* the targets past 0, read as attachment 0 is (hakios-metal draws into the ones the function writes and clears the
	 * ones that ask for a Clear; the ones it does not write it leaves as they are) */
	for (NSUInteger i = 1; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		id t = c != nil ? [c texture] : nil;

		if (t == nil) {
			continue;
		}
		if (![t isKindOfClass:[HakiosMetalTexture class]] || ([t usage] & MTLTextureUsageRenderTarget) == 0) {
			snprintf(why, size, "colour attachment %lu is a %s%s", (unsigned long)i, class_getName(object_getClass(t)),
				 [t isKindOfClass:[HakiosMetalTexture class]] ? " made without MTLTextureUsageRenderTarget" : ", not a texture of this device");
			return NO;
		}
		/* (a 2D array's layer or a cube's face is its slice, a 3D texture's plane its depth plane: hakios-metal draws
		 * into that one, and refuses one past the texture's) */
		{
			MTLClearColor cc = [c clearColor];
			struct hakios_metal_color_attachment *m = &pass->more[i - 1];
			unsigned store;

			if (!hm_store_of(c, i, &store, why, size)) {
				return NO;
			}
			/* A memoryless texture is not kept past its pass, whatever the store action says: in GMEM it is not
			 * stored. CoreAnimation's main pass has two (RGBA16Float and its path mask, R32Float) and stores both,
			 * 12 bytes a pixel, 18 MB a frame out of the tiles for nothing */
			if ([(HakiosMetalTexture *)t hakiosMemoryless] && store != 0 && (hm_gmem_off() & 4096) == 0) {   /* (4096: stored) */
				HM_ONCE("a memoryless colour attachment asked to be stored: not stored, as Metal keeps nothing of one past its pass\n");
				store = 0;
			}
			m->texture = [(HakiosMetalTexture *)t hakiosTexture];
			m->level = (unsigned)[c level];
			m->slice = (unsigned)([t textureType] == MTLTextureType3D ? [c depthPlane] : [c slice]);
			m->load_action = (unsigned)[c loadAction];
			/* ...and nothing of one is there to load: Load (1) of a memoryless texture reads memory no pass of this frame wrote; DontCare
			 * keeps the tiles from fetching it from DRAM (metal_memoryless_gmem=0: as before) */
			if ([(HakiosMetalTexture *)t hakiosMemoryless] && m->load_action == MTLLoadActionLoad && hm_memoryless_load_dropped()) {
				HM_ONCE("a memoryless colour attachment asked to be loaded: not loaded (its contents are undefined at the start of a pass)\n");
				m->load_action = MTLLoadActionDontCare;
			}
			m->store_action = store;
			m->clear_color[0] = cc.red;
			m->clear_color[1] = cc.green;
			m->clear_color[2] = cc.blue;
			m->clear_color[3] = cc.alpha;
		}
	}
	if (t0 != nil && ![t0 isKindOfClass:[HakiosMetalTexture class]]) {
		snprintf(why, size, "the texture of colour attachment 0 is a %s, not a texture of this device", class_getName(object_getClass(t0)));
		return NO;
	}
	if (t0 != nil && ([t0 usage] & MTLTextureUsageRenderTarget) == 0) {
		snprintf(why, size, "the texture of colour attachment 0 was made with usage %#lx, without MTLTextureUsageRenderTarget (4); a "
			 "draw into it is refused", (unsigned long)[t0 usage]);
		return NO;
	}
	/* (colour attachment 0's slice or depth plane as the others', below) */
	if (t0 != nil && !hm_store_of(c0, 0, &pass->store_action, why, size)) {
		return NO;
	}
	if ([c0 storeAction] == MTLStoreActionCustomSampleDepthStore) {
		snprintf(why, size, "colour attachment 0 has store action CustomSampleDepthStore (5), a depth store action, on a colour attachment");
		return NO;
	}
	if ([c0 storeActionOptions] != MTLStoreActionOptionNone) {
		HM_ONCE("a colour attachment carries store action options %#lx (custom sample positions); one sample here, nothing to position\n",
			(unsigned long)[c0 storeActionOptions]);
	}
	depth = [[d depthAttachment] texture];
	stencil = [[d stencilAttachment] texture];
	if (stencil != nil && stencil != depth) {
		snprintf(why, size, "a stencil attachment (%s) that is not the depth attachment's texture; the stencil served is the S8 "
			 "plane of the one Depth32Float_Stencil8 texture both name", class_getName(object_getClass(stencil)));
		return NO;
	}
	if (depth != nil && ![depth isKindOfClass:[HakiosMetalTexture class]]) {
		snprintf(why, size, "the depth attachment is a %s, not a texture of this device", class_getName(object_getClass(depth)));
		return NO;
	}
	if ([d visibilityResultBuffer] != nil) {
		/* occlusion queries: each draw's -setVisibilityResultMode:offset: counts into it (hakios-metal's draw) */
		if (![[d visibilityResultBuffer] isKindOfClass:[HakiosMetalBuffer class]]) {
			snprintf(why, size, "the visibility result buffer is a %s, not a buffer of this device",
				 class_getName(object_getClass([d visibilityResultBuffer])));
			return NO;
		}
		pass->visibility = [(HakiosMetalBuffer *)[d visibilityResultBuffer] hakiosBuffer];
	}
	if ([d renderTargetArrayLength] > 1) {
		snprintf(why, size, "renderTargetArrayLength %lu (layered rendering); one layer is served", (unsigned long)[d renderTargetArrayLength]);
		return NO;
	}
	if ([d defaultRasterSampleCount] > 1) {
		snprintf(why, size, "defaultRasterSampleCount %lu; one sample is served", (unsigned long)[d defaultRasterSampleCount]);
		return NO;
	}
	if ([d rasterizationRateMap] != nil) {
		snprintf(why, size, "a rasterization rate map is set (variable rate shading); not served");
		return NO;
	}
	if ([d imageblockSampleLength] != 0 || [d threadgroupMemoryLength] != 0 || [d tileWidth] != 0 || [d tileHeight] != 0) {
		HM_ONCE("a render pass asks for tile shading state (imageblock %lu bytes, threadgroup memory %lu, tile %lux%lu); this GPU has no "
			"tile memory and no tile pipeline can be made, so the numbers decide nothing\n", (unsigned long)[d imageblockSampleLength],
			(unsigned long)[d threadgroupMemoryLength], (unsigned long)[d tileWidth], (unsigned long)[d tileHeight]);
	}
	/* Unknown (4) is Metal's "decided later by -setColorStoreAction:"; until then it is a store, which is what sysmem does
	 * anyway: the RB writes the memory as it draws, there is no tile to store from */
	if (t0 == nil && depth == nil && pass->more[0].texture == NULL && pass->more[1].texture == NULL && pass->more[2].texture == NULL &&
	    pass->more[3].texture == NULL && pass->more[4].texture == NULL && pass->more[5].texture == NULL && pass->more[6].texture == NULL) {
		snprintf(why, size, "the pass has no attachment at all (no colour texture, no depth); nothing to draw into");
		return NO;
	}
	pass->color0 = t0 != nil ? [(HakiosMetalTexture *)t0 hakiosTexture] : NULL;
	pass->color0_level = (unsigned)[c0 level];   /* the core refuses a level past the texture's, with the numbers */
	pass->color0_slice = t0 != nil ? (unsigned)([t0 textureType] == MTLTextureType3D ? [c0 depthPlane] : [c0 slice]) : 0;
	/* (with no texture at 0 its actions say nothing; a Load spends no Clear on an attachment that is not there) */
	pass->load_action = t0 != nil ? (unsigned)[c0 loadAction] : (unsigned)MTLLoadActionLoad;
	if (t0 != nil && hm_timeline_on() && [t0 width] >= 1000 && [t0 height] >= 2000) {
		static unsigned seen[3], told, formats[8][2];
		if (pass->load_action < 3) seen[pass->load_action]++;
		for (unsigned f = 0; f < 8; f++) {
			if (formats[f][0] == (unsigned)[t0 pixelFormat] || formats[f][1] == 0) {
				formats[f][0] = (unsigned)[t0 pixelFormat];
				formats[f][1]++;
				break;
			}
		}
		static unsigned acts[3][2];
		if (pass->more[0].texture != NULL && pass->more[0].load_action < 3) acts[pass->more[0].load_action][pass->more[0].store_action ? 1 : 0]++;
		if (told % 200 == 199) {
			hm_print("timeline: attachment 1's load/store: dontcare %u/%u, load %u/%u, clear %u/%u (not stored/stored)\n", acts[0][0], acts[0][1], acts[1][0],
				 acts[1][1], acts[2][0], acts[2][1]);
		}
		static unsigned more[4];
		unsigned extra = 0;
		for (unsigned i = 0; i < 7; i++) extra += pass->more[i].texture != NULL;
		more[extra < 3 ? extra : 3]++;
		if (told % 200 == 199) hm_print("timeline: full-screen passes with 0, 1, 2, 3+ more colour attachments: %u %u %u %u\n", more[0], more[1], more[2], more[3]);
		if (++told % 200 == 0) {
			hm_print("timeline: full-screen passes by load action: dontcare %u load %u clear %u; by format: %u x%u, %u x%u, %u x%u, %u x%u\n", seen[0], seen[1],
				 seen[2], formats[0][0], formats[0][1], formats[1][0], formats[1][1], formats[2][0], formats[2][1], formats[3][0], formats[3][1]);
		}
	}
	/* (pass->store_action is hm_store_of's, read above with the resolve) */
	clear = [c0 clearColor];
	pass->clear_color[0] = clear.red;
	pass->clear_color[1] = clear.green;
	pass->clear_color[2] = clear.blue;
	pass->clear_color[3] = clear.alpha;
	if (depth != nil) {
		/* the depth attachment: Metal's actions passed through (Unknown, 4, is a store until -setDepthStoreAction: says
		 * otherwise, as for colour), the clear depth read only for a Clear; hakios-metal judges the format and size */
		MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];

		pass->depth = [(HakiosMetalTexture *)depth hakiosTexture];
		pass->depth_level = (unsigned)[da level];   /* the core refuses one past the texture's */
		pass->depth_slice = (unsigned)[da slice];   /* a depth 2D array's layer (a shadow cascade); the core refuses one past them */
		pass->depth_load_action = (unsigned)[da loadAction];
		pass->depth_store_action = [da storeAction] == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)[da storeAction];
		pass->clear_depth = [da clearDepth];
	}
	if (stencil != nil) {
		MTLRenderPassStencilAttachmentDescriptor *sa = [d stencilAttachment];

		pass->stencil = [(HakiosMetalTexture *)stencil hakiosTexture];
		pass->stencil_load_action = (unsigned)[sa loadAction];
		pass->stencil_store_action = [sa storeAction] == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)[sa storeAction];
		pass->clear_stencil = [sa clearStencil] & 0xff;
	}
	*texture = t0;
	return YES;
}

/* whether a pass still owes a Clear -- of any colour attachment or of the depth -- and its Clears spent (made Loads) once
 * a draw or the pass's own clear has recorded them: one fill per attachment and pass, however many draws follow */
static BOOL
hm_owes_clear(const struct hakios_metal_render_pass *pass)
{
	if (pass->load_action == (unsigned)MTLLoadActionClear || (pass->depth != NULL && pass->depth_load_action == (unsigned)MTLLoadActionClear) ||
	    (pass->stencil != NULL && pass->stencil_load_action == (unsigned)MTLLoadActionClear)) {
		return YES;
	}
	for (int i = 0; i < 7; i++) {
		if (pass->more[i].texture != NULL && pass->more[i].load_action == (unsigned)MTLLoadActionClear) {
			return YES;
		}
	}
	return NO;
}

static void
hm_spend_clears(struct hakios_metal_render_pass *pass)
{
	pass->load_action = (unsigned)MTLLoadActionLoad;
	pass->depth_load_action = (unsigned)MTLLoadActionLoad;
	pass->stencil_load_action = (unsigned)MTLLoadActionLoad;
	for (int i = 0; i < 7; i++) {
		pass->more[i].load_action = (unsigned)MTLLoadActionLoad;
	}
}

/* A copy a command buffer draws into (or a kernel stores into) goes back into its surface when the buffer completes: the
 * claim on it is taken here, and let go by the completed handler, or at its dealloc if the buffer is never committed */
static void
hm_shadow_written(HakiosMetalTexture *t, HakiosMetalCommandBuffer *cb)
{
	if (![cb hakiosClaimShadowRoot:[t hakiosShadowRoot]]) return;
	HakiosShadowWrite *write = [[HakiosShadowWrite alloc] initWithTexture:t];

	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		(void)done;
		[write finish];
	}];
	[write release];
}

/* A surface drawn into through a copy of its rows (-hakiosShadow:): the copy as the surface is now, for a Load, and
 * what the pass drew back into the surface once the command buffer is done -- as for a kernel's writes */
static void
hm_shadow_targets(MTLRenderPassDescriptor *d, id<MTLCommandBuffer> cb)
{
	for (NSUInteger i = 0; i < 8; i++) {
		id t = [[[d colorAttachments] objectAtIndexedSubscript:i] texture];
		id r = [[[d colorAttachments] objectAtIndexedSubscript:i] resolveTexture];

		/* a resolve lands in its copy too: the same refresh and write-back as a draw (before the skips below) */
		if (r != nil && [r isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)r hakiosIsShadow]) {
			[(HakiosMetalTexture *)r hakiosRefreshShadow];
			[(HakiosMetalTexture *)r hakiosKernelWritesShadow];   /* (a copy made without RenderTarget still gets its write-back) */
			hm_shadow_written((HakiosMetalTexture *)r, (HakiosMetalCommandBuffer *)cb);
		}
		if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosIsTurned]) {
			[(HakiosMetalCommandBuffer *)cb hakiosTurnAtCommit:t];
			continue;
		}
		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]] || ![(HakiosMetalTexture *)t hakiosIsShadow]) {
			continue;
		}
		[(HakiosMetalTexture *)t hakiosRefreshShadow];
		hm_shadow_written((HakiosMetalTexture *)t, (HakiosMetalCommandBuffer *)cb);
	}
}

/* A pass that cannot be served ends the command buffer in error and gives NO encoder: a caller then sends its draws
 * to nil, and -commit reports the sentence. (The alternative, an encoder that fails its draws one by one, was measured
 * no clearer in the earlier plug-in, and a nil texture in a drawable was what cost it most -- here the nil is said.) */
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	struct hakios_metal_render_pass pass;
	HakiosMetalTexture *texture = nil;
	char why[256];

	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		hakios_metal_cb_refuse(_cb, why);
		return nil;
	}
	{
		HakiosMetalRenderCommandEncoder *encoder = [[[HakiosMetalRenderCommandEncoder alloc] initWithHakiosCommandBuffer:self pass:&pass
													     colorTexture:texture] autorelease];

		hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
		if (texture != nil && [texture iosurface] != NULL) _ioTarget = YES;

		[encoder hakiosTakeResolves:descriptor];   /* hm_read_render_pass judged them */
		return encoder;
	}
}

/* a parallel encoder splits one pass across threads, each sub-encoder its own object (HakiosMetalParallelRenderCommandEncoder) */
- (id)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	struct hakios_metal_render_pass pass;
	HakiosMetalTexture *texture = nil;
	char why[256];

	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a parallel render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		hakios_metal_cb_refuse(_cb, why);
		return nil;
	}
	hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
	if (texture != nil && [texture iosurface] != NULL) _ioTarget = YES;
	return [[[HakiosMetalParallelRenderCommandEncoder alloc] initWithHakiosCommandBuffer:self pass:&pass colorTexture:texture
											descriptor:descriptor] autorelease];
}

- (id)resourceStateCommandEncoder
{
	hm_refusal(self, _cmd, "has no sparse textures to map; it returns nil");
	return nil;
}

- (id)accelerationStructureCommandEncoder
{
	hm_refusal(self, _cmd, "has no ray tracing; it returns nil");
	return nil;
}

/* --- ordering --- */

/* Metal's -enqueue reserves this buffer's place in the queue's order before it is committed. hakios-metal runs
 * command buffers in COMMIT order, so a buffer enqueued first and committed second runs second: said once, because
 * that is the one case where the order an application asked for is not the order it gets. */
- (void)enqueue
{
	HM_ONCE("a command buffer was enqueued; this plug-in runs command buffers in the order they are COMMITTED, so a "
		"place reserved by enqueue is not kept\n");
}

/*
 * The work goes to the GPU here. hakios_metal_cb_commit submits synchronously (the status is 'scheduled' when it
 * returns) and runs the one callback on the queue's thread after completion or error -- or on THIS thread, inside
 * the call, for a buffer whose recording already failed, which is why nothing after the call assumes the callback has
 * not run yet. The object is retained across its own flight and released by the callback, so a buffer an application
 * released right after -commit lives until its handlers have run, as Metal's do.
 */
/*
 * boot-arg metal_fps (a diagnostic): every two seconds of a process's command buffers, how many frames it presented, how
 * many buffers it committed, how long the GPU was busy with them, how long -commit kept the caller's thread and how
 * long a buffer took from commit to completion. Which of the three is near the two seconds says where a low frame
 * rate comes from: the GPU, the driver's own work on the caller's thread, or the waiting between them.
 */
static struct {
	pthread_mutex_t lock;
	double since;
	unsigned presents, buffers;
	double gpu, commit, latency, latencyMax;
	unsigned passes, draws, dispatches, copies, gmemPasses, tiles;
	double shadowIn, shadowOut;   /* seconds in surface copies: taken from the surface, written back into it */
	unsigned shadowIns, shadowOuts;
	struct { unsigned kind, width, height, draws, tiles; double us; char why[96]; char detail[360]; } slowest[4];   /* the slowest passes of the period (WHY: a sysmem pass's reason) */
	double passUs;                /* all passes timed, together */
	char gmemWhy[160];            /* the last reason a pass stayed in sysmem */
	struct { char name[96]; unsigned count; double us; double px; unsigned big; } programs[48];   /* metal_fps=draws: GPU time by program */
	BOOL heavyShown;              /* metal_fps=draws: a heavy pass's draws printed this period */
	/* the gaps between one commit and the next, where something moves (under 0.25 s): on time for 60 Hz (20 ms at
	 * most), a frame missed (to 50), a stall (past 50) -- what a user sees as smooth or not, which the GPU's busy
	 * time alone does not say */
	double lastCommit;
	unsigned gapsOnTime, gapsLate, gapsStall;
	double encode, encodeMax;
	unsigned held;
	double waited;
	unsigned waits;
	double drawCpu, coreCpu;
	unsigned drawCalls;
	unsigned drawsOn[8];   /* the draw calls on each processor (TPIDR_EL0's number), and their time there */
	double drawUsOn[8];
	uint64_t lastTpidr;
	double sampledBytes[6];   /* metal_fps=timeline: the bound fragment textures' sizes, by hakiosStorageKind */
	struct { unsigned w, h, origin; double bytes; } bySize[16];
	double lastFrame;               /* frame pacing: the start of the last frame (commits within 3 ms of each other are one) */
	unsigned frameBins[500];        /* ...frame-to-frame times of this window, 0.5 ms bins to 250 ms */
	unsigned frameBinsAll[500];     /* ...and of the whole run so far */
	unsigned frames, framesAll;
	double frameWorst, frameWorstAll;
	unsigned runLen;                /* consecutive frames within 50 ms: three of them and the screen is moving */
	BOOL moving;
	unsigned idleFrames;            /* first frames after a pause, not counted in the pacing */
	double sinceFrameLatencyMax;    /* the longest commit-to-completion since the last frame began */
	double hitchSlowUs;             /* the slowest pass timed since the last frame began, and what it was */
	char hitchSlow[360];
	unsigned long long snapBuffers, snapKb, snapTexMiss, snapStageMiss, snapPipelines, snapCbs;
	unsigned cbsSince;
	unsigned binnedPasses;          /* GMEM passes binned by the hardware in this window */
	BOOL binningOff;                /* the queue's binning was turned off by an overrun of a visibility stream */
	unsigned long long gmemLoad, gmemStore, splitStore;   /* bytes the GMEM passes loaded and stored, and what the split ones stored */
	unsigned splitPasses;
	double snapEncode, snapWaited, snapProcCpu, snapThreadCpu, snapLoadMs, snapCompileMs;   /* the breakdown's baselines at the last frame's start */
	unsigned long long snapPipeNs;
	unsigned snapComputePipes;
	struct fs_state fs;             /* the second score (frame_score.h): its state, this window's figure and the run's */
	struct fs_figure fsWin, fsAll;
} hm_fps = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {{0, 0, 0, 0, 0, 0}}, 0, "", {{"", 0, 0}}, NO, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {0}, {0}, 0, {0}, {{0, 0, 0, 0}} };

/* boot-arg metal_gmem=1: tiled rendering (render::Options::gmem) for a pass that can have it, GMEM or sysmem chosen by
 * what each cost such passes before (hakios_metal_cb_set_gmem_tuned). Off by default: for CoreAnimation it won nothing
 * -- a pass of 23 draws took the GPU 5 ms in GMEM against 0.13 in sysmem, and SpringBoard's tour as a whole 7.1 ms a
 * command buffer against 6.5 -- since its passes touch little of the screen and read it back through framebuffer fetch,
 * which the texture unit does from GMEM at a quarter of its rate from memory. A game blending whole screens gains. */
static BOOL
hm_gmem_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_gmem=1") != NULL;
	}
	return on != 0;
}

/*
 * The hardware's binning in a GMEM pass -- a pass over the draws first, so that each tile is given only the draws that
 * reach it -- is on with boot-arg metal_gmem_binning=1, which is the davinci board.dts default (metal_gmem_off's 16 turns it
 * off). The alert left out of every other frame while a finger moved on it (a recording: 7 and 26 frames in 750 shown without
 * it) was the bin indexing of a pass tiled over a corner of the screen, fixed in 6d7ddb06 (logs 061609/062532/065726, now
 * pruned) by not binning such passes. metal_gmem_binning=2 bins them too, on the window's own grid (gmemAlignToBins), opt-in
 * until a person has looked at the screen.
 */
/* boot-arg metal_gmem_skip_empty (default 1 since 2026-12-09; =0 turns it off): a binned GMEM pass loads and stores a tile's attachments (the ones the tile does not clear)
 * only where the binning pass found a primitive in its bin (CP_REG_TEST of VSC_STATE_REG, CP_COND_REG_EXEC: fd6_gmem.c's emit_conditional_ib).
 * Needs metal_gmem_binning=1 to have any effect. */
static int
hm_gmem_skip_empty(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_gmem_skip_empty=0") ? 0 : 1;   /* default on since 2026-12-09 (davinci A/B +2 fps; user saw no glitches) */
		hm_print("gmem: metal_gmem_skip_empty=%d\n", on);
	}
	return on;
}

/* boot-arg metal_fetch_barrier=0|1 (default 0): the sysmem framebuffer-fetch barrier. 0: WFI, colour CCU flush, wait for its word, cache invalidate, WFI.
 * 1: as turnip's tu6_emit_flushes: flush event, cache invalidate, one WFI. */
static unsigned
hm_fetch_barrier(void)
{
	static int mode = -1;

	if (mode < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		mode = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_fetch_barrier=")) != NULL)
			mode = atoi(at + strlen("metal_fetch_barrier=")) != 0;
		hm_print("fetch barrier: metal_fetch_barrier=%d\n", mode);
	}
	return (unsigned)mode;
}

/* boot-arg metal_pass_sync=0|1|2 (default 1): what a pass's tail waits for. 0: the wait for idle, the colour (and depth) CCU flush
 * with its wait, the cache flush with its wait, after every pass. 1: the cache flush only after a pass whose stages store to
 * buffers (the next pass invalidates the texture cache as it begins). 2: and no wait for idle ahead of the CCU flush, whose word
 * is waited for anyway. The fps report's "pass tails" line counts what was encoded either way, for the A/B. */
static unsigned
hm_pass_sync(void)
{
	static int level = -1;

	if (level < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		level = 1;   /* (1 since the run 195552: 33.5 fps against 30.5, completion p90 24.6 ms against 30.5, 223 flush events against 336) */
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_pass_sync=")) != NULL) {
			level = atoi(at + strlen("metal_pass_sync="));
			if (level < 0 || level > 2) level = 1;
		}
		hm_print("pass tails: metal_pass_sync=%d\n", level);
	}
	return (unsigned)level;
}

/* boot-arg metal_gmem_tile_wfi=0|1 (default 1): the wait for idle after each GMEM tile's stores. 0 leaves it out (turnip has none there). */
static unsigned
hm_gmem_tile_wfi(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		on = 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_gmem_tile_wfi=")) != NULL)
			on = atoi(at + strlen("metal_gmem_tile_wfi=")) != 0;
		hm_print("gmem tiles: metal_gmem_tile_wfi=%d\n", on);
	}
	return (unsigned)on;
}

/* boot-arg metal_overlap=N (default 0 = off): CPU/GPU overlap. A command buffer's words went to the GPU only at -commit, so for
 * the 5 to 30 ms a frame took to encode (167 draws, 29 us each, then "a buffer made to committed 12 ms on average") the core had
 * nothing of that frame, and was 50% busy while frames ran late (logs 112144, 111529). With N the plug-in gives each closed pass to
 * the GPU as soon as at least N draws have closed since the last slice, the rest at the commit; the fences complete in order, the
 * last is the buffer's. Not with metal_defer, not for a buffer that waits for an event, and a buffer that another was committed
 * in front of is given whole. N=1 slices after every pass. */
static unsigned
hm_overlap(void)
{
	static int n = -1;

	if (n < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		n = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_overlap=")) != NULL) {
			n = atoi(at + strlen("metal_overlap="));
			if (n < 0) n = 0;
		}
		hm_print("overlap: metal_overlap=%d\n", n);
	}
	return (unsigned)n;
}

static unsigned
hm_binning_level(void)
{
	static int level = -1;

	if (level < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		int found = 0;   /* (stored once: another thread's first call must not see a 0 before the 1 or 2) */

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			if (strstr(args, "metal_gmem_binning=2") != NULL)
				found = 2;
			else if (strstr(args, "metal_gmem_binning=1") != NULL)
				found = 1;
		}
		level = found;
	}
	return (hm_gmem_off() & 16) != 0 ? 0 : (unsigned)level;
}

/*
 * metal_full_state=1: every draw encodes all of its register state (and leaves out what the registers already hold), as before
 * the per-pass dirty tracking of register groups -- the switch to try first when a draw's state looks stale on the phone
 */
static BOOL
hm_full_state(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_full_state=1") != NULL;
	}
	return on != 0;
}

/*
 * metal_dirty_groups=MASK (decimal or 0x hex): which register groups the per-pass dirty tracking covers, a bit each -- 0 pass (target,
 * MRT, MSAA), 1 config (SP/HLSQ_xS_CONFIG), 2 progVs, 3 progFs, 4 vfd, 5 link (VPC, FS in/out), 6 rast, 7 viewport, 8 blend/depth/stencil;
 * a group with its bit clear is encoded whole every draw; bit 9 (0x200) also tracks the bodies of a binned GMEM pass (otherwise they keep
 * every draw's whole state). 0x1ff when absent; metal_full_state=1 is the same as 0.
 */
static unsigned
hm_dirty_groups(void)
{
	static long mask = -1;

	if (mask < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		mask = 0x1ff;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dirty_groups=")) != NULL) {
			mask = strtol(at + strlen("metal_dirty_groups="), NULL, 0) & 0x3ff;
		}
	}
	return (unsigned)mask;
}

/* metal_fps=draws: each draw of a sysmem pass timed alone, by program (only sysmem passes are: without metal_gmem=1) */
static unsigned
hm_draw_time_every(void)
{
	static int n = -1;

	if (n < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		n = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_draw_time=")) != NULL ? atoi(at + 16) : 0;
		if (n < 0) n = 0;
	}
	return (unsigned)n;
}

/* (metal_draw_time=N also: the draws of every Nth buffer, GMEM passes' inside one bin, reported as metal_fps=draws reports them) */
static BOOL
hm_fps_draws_explicit(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=draws") != NULL;
	}
	return on != 0;
}

static BOOL
hm_fps_draws(void)
{
	return hm_fps_draws_explicit() || hm_draw_time_every() != 0;
}

/* boot-arg metal_gmem_off=N: GMEM's refinements off by the bits of N (hakios_metal_cb_set_gmem_off; 8: the choice of GMEM
 * or sysmem by what each costs, hakios_metal_cb_set_gmem_tuned; 16: the hardware's binning, where metal_gmem_binning=1
 * turns it on (hm_binning_level), hakios_metal_cb_set_gmem_binning; 32: every fragment texture the null one, wrong pictures but each draw's time without
 * its texture reads, hakios_metal_cb_set_null_fs_textures; 64: no barrier before a tile's fetch, the rasterizer's
 * ordering alone; 128: every draw of a GMEM pass in that ordering, no barrier; 256: CoreAnimation's path_blit and path_clear
 * as it asks for them, as metal_paths=0 does; 512: a pass's fetching draws counted as any other against metal_gmem_draws,
 * not weighted; 1024: a tile's fetch barrier with a wait for idle before its CACHE_INVALIDATE too, as before; 2048: the path
 * renderer's draws left out, a wrong picture, to time what they cost; 4096: a memoryless colour attachment stored when its
 * pass asks for that, as before; 16384: a fetching draw in sysmem with the barrier alone, its own primitives unordered,
 * as before -- RenderBox's icons then lose rows; 32768: a pass whose like cleared metal_gmem_draws last time recorded
 * both ways all the same, as before; 65536: GMEM shared among all of a pass's attachments, not those its like touched
 * lately, as before; 131072: accepted, what is now the default -- a tile's fetch barrier as the CACHE_INVALIDATE alone, no wait for idle after it
 * (fd6_draw.cc's form; run 001017 44.3 fps against 41.2/41.8, no wrong picture seen); 262144: that barrier's wait for idle after
 * the event, as before (nothing with 64 or 128)), for a bisect.
 * metal_gmem_cycle=N,N,...@SECONDS instead: each of those values in turn, SECONDS (20 when not given) each, from the
 * first command buffer on, and around again -- several settings timed in one boot, each change printed */
static unsigned hm_gmem_off_base(void);
static unsigned
hm_gmem_off(void)
{
	/* metal_memoryless=2: memoryless textures made lazily, but their tiles as real memory's (kGmemMemorylessReal, 1 << 30): a bisect for
	 * the lock-screen clock (the sink address, the dropped loads and stores of the tiles-alone way, against the lazy allocation) */
	static int real = -1;

	if (real < 0) real = hm_boot_arg_set("metal_memoryless=2");
	return hm_gmem_off_base() | (real ? 1u << 30 : 0);
}
static unsigned
hm_gmem_off_base(void)
{
	static int bits = -1;
	static unsigned cycle[8], cycleCount, cycleSeconds = 20, shown = ~0u;
	static double cycleFrom;

	if (bits < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		bits = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			if ((at = strstr(args, "metal_gmem_off=")) != NULL) {
				bits = atoi(at + strlen("metal_gmem_off="));
			}
			if ((at = strstr(args, "metal_gmem_cycle=")) != NULL) {
				at += strlen("metal_gmem_cycle=");
				while (cycleCount < 8 && *at >= '0' && *at <= '9') {
					cycle[cycleCount++] = (unsigned)strtoul(at, (char **)&at, 10);
					at += *at == ',' ? 1 : 0;
				}
				if (*at == '@' && atoi(at + 1) > 0) {
					cycleSeconds = (unsigned)atoi(at + 1);
				}
				cycleFrom = hm_now();
			}
		}
	}
	if (cycleCount == 0) {
		return (unsigned)bits;
	}
	const unsigned i = (unsigned)((hm_now() - cycleFrom) / cycleSeconds) % cycleCount;
	if (i != shown) {
		shown = i;
		static unsigned turns;
		hm_print("metal_gmem_cycle: turn %u: metal_gmem_off=%u from now, for %u s\n", ++turns, cycle[i], cycleSeconds);
	}
	return cycle[i];
}

/* boot-arg metal_gmem_draws=N: GMEM for a pass whose like had at least N draws in the frame before
 * (hakios_metal_cb_set_gmem_min_draws), sysmem for the rest; 56 when not given, 0 turns it off. SpringBoard's tour: its
 * heavy passes in GMEM 14 ms where 80 draws took 12 to 32 in sysmem, 18 where 141 took 19 to 23, the light ones left
 * in sysmem, the GPU's whole time the same (4.48 s against 4.43). */
static unsigned
hm_gmem_draws(void)
{
	static int draws = -1;

	if (draws < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		draws = 56;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_gmem_draws=")) != NULL) {
			draws = atoi(at + strlen("metal_gmem_draws="));
		}
	}
	return (unsigned)draws;
}

static BOOL
hm_fps_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		const BOOL got = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0;

		on = got && strstr(args, "metal_fps") != NULL;
		if (got && strstr(args, "ui_bench=") != NULL) {
			on = 1;   /* the scripted run's window needs the frame counting */
			hm_bench_register();
		}
		/* the encoder's per-phase counters (the "draw cpu:" line), unless metal_phases=0: a few counter reads a draw */
		if (on && !(got && strstr(args, "metal_phases=0") != NULL)) hakios_metal_draw_phases_enable(1);
	}
	return on != 0;
}

/*
 * boot-arg metal_fps_lockfree=0 turns this off (default on): a draw call's own statistics (hm_fps_drew, hm_fps_core: its
 * time, the draw count, the processor it ran on) are added to atomic counters, not under hm_fps.lock. The draw path took
 * that lock twice a draw -- 17005 draws in one 2 s window of logs/134554-run.log, about 240 a frame -- and the
 * completion thread holds the same lock for its per-buffer bookkeeping (a loop over the buffer's 44 passes) and, every
 * 2 s, for the whole window report; a draw that met it held waited, as a futex wait and a context switch (that window:
 * 0.31 context switches and 0.45 unix system calls per draw). The counters are folded into hm_fps at the start of each
 * window's report, under the lock, so the "draw calls" lines read as before. =0: the old path, the lock at every draw.
 */
static struct {
	uint64_t ns, coreNs, calls;   /* (plain words: the __atomic builtins work on them) */
	uint64_t on[8], onNs[8];
} hm_draw_atomic;

/* boot-arg metal_draw_timers=1 (default OFF; the "metal: draw parts" line of the metal_fps window): mach ticks of the plug-in's
 * part of a draw, summed per part -- entry (hakiosDrawOnce's checks), key (the program lookup), bind (the buffers, textures and
 * samplers it hands the core). One predictable branch a draw when off. Relaxed atomics: draws may come from several threads. */
enum { hm_dt_entry, hm_dt_key, hm_dt_bind, hm_dt_parts };
static uint64_t hm_dt_ticks[hm_dt_parts];
static int hm_dt_flag = -1;

static BOOL
hm_draw_timers(void)
{
	if (hm_dt_flag < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		hm_dt_flag = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_draw_timers=1") != NULL;
	}
	return hm_dt_flag == 1;
}

/* the part since LAST (mach ticks, moved to now) goes to SLOT */
static inline void
hm_dt_add(uint64_t *last, int slot)
{
	const uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&hm_dt_ticks[slot], now - *last, __ATOMIC_RELAXED);
	*last = now;
}

static bool
hm_fps_lockfree(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps_lockfree=0") != NULL ? 0 : 1;
	}
	return on != 0;
}

/* (with the lock held, at a window's report) what the draws added since the last into hm_fps */
static void
hm_fps_fold_draws(void)
{
	hm_fps.drawCpu += (double)__atomic_exchange_n(&hm_draw_atomic.ns, 0, __ATOMIC_RELAXED) / 1e9;
	hm_fps.coreCpu += (double)__atomic_exchange_n(&hm_draw_atomic.coreNs, 0, __ATOMIC_RELAXED) / 1e9;
	hm_fps.drawCalls += (unsigned)__atomic_exchange_n(&hm_draw_atomic.calls, 0, __ATOMIC_RELAXED);
	for (unsigned c = 0; c < 8; c++) {
		hm_fps.drawsOn[c] += (unsigned)__atomic_exchange_n(&hm_draw_atomic.on[c], 0, __ATOMIC_RELAXED);
		hm_fps.drawUsOn[c] += (double)__atomic_exchange_n(&hm_draw_atomic.onNs[c], 0, __ATOMIC_RELAXED) / 1e3;
	}
}

/* the thread that committed last (its pthread_threadid_np id): the "threads by CPU" line marks it */
static uint64_t hm_commit_tid;

/*
 * boot-arg metal_thread_cpu=0 turns this off (default on, the window server only): with each 2 s "fps:" window, the
 * process's threads by the CPU they used in it, the eight busiest:
 *
 *   fps: ... threads by CPU (ms in 2.0 s, user+system, *: the last committer; ...): *NAME tid T pri P MS, ... N others MS; all MS
 *
 * The window's "user N ms, system N ms (all threads)" line says how much the process used, the "lf" lines how much of
 * a slow frame the committing thread did (6-7 ms of about 16 in logs/134554); this says which threads did the rest:
 * CoreAnimation's render thread, the plug-in's completion and pool threads, the event threads. One task_threads() and
 * two thread_info() a thread every 2 s (about 40 threads: some 100 system calls, a fraction of a millisecond, on the
 * completion thread and after the statistics lock is let go).
 */
static bool
hm_thread_cpu_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = hm_window_server() && !(sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_thread_cpu=0") != NULL);
	}
	return on != 0;
}

static void
hm_thread_cpu_report(double span)
{
#define HM_TCPU 160
	static struct { uint64_t tid, ns; } prev[HM_TCPU];
	static unsigned nprev;
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;   /* (two windows' reports never overlap; if they would, the second is left out) */
	struct { uint64_t tid, ns, d; int pri; char name[24]; } now[HM_TCPU];
	unsigned n = 0;
	thread_act_array_t threads;
	mach_msg_type_number_t count = 0;
	uint64_t all = 0, others = 0;
	unsigned othersN = 0;
	const uint64_t committer = __atomic_load_n(&hm_commit_tid, __ATOMIC_RELAXED);
	char line[900];
	int at;

	if (pthread_mutex_trylock(&one) != 0) {
		return;
	}
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
		pthread_mutex_unlock(&one);
		return;
	}
	for (mach_msg_type_number_t t = 0; t < count; t++) {
		thread_identifier_info_data_t id;
		thread_extended_info_data_t ext;
		mach_msg_type_number_t idn = THREAD_IDENTIFIER_INFO_COUNT, extn = THREAD_EXTENDED_INFO_COUNT;

		if (n < HM_TCPU && thread_info(threads[t], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &idn) == KERN_SUCCESS &&
		    thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &extn) == KERN_SUCCESS) {
			now[n].tid = id.thread_id;
			now[n].ns = ext.pth_user_time + ext.pth_system_time;
			now[n].pri = ext.pth_curpri;
			strlcpy(now[n].name, ext.pth_name, sizeof(now[n].name));
			now[n].d = now[n].ns;   /* (a thread not seen at the last window: all of its time, which is this window's or close) */
			for (unsigned i = 0; i < nprev; i++) {
				if (prev[i].tid == now[n].tid) {
					now[n].d = now[n].ns >= prev[i].ns ? now[n].ns - prev[i].ns : 0;
					break;
				}
			}
			n++;
		}
		mach_port_deallocate(mach_task_self(), threads[t]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
	for (unsigned i = 0; i < n; i++) {
		prev[i].tid = now[i].tid;
		prev[i].ns = now[i].ns;
		all += now[i].d;
	}
	nprev = n;
	pthread_mutex_unlock(&one);
	/* the eight busiest to the front */
	for (unsigned r = 0; r < 8 && r < n; r++) {
		unsigned best = r;

		for (unsigned k = r + 1; k < n; k++) {
			if (now[k].d > now[best].d) best = k;
		}
		if (best != r) {
			typeof(now[0]) x = now[r];
			now[r] = now[best];
			now[best] = x;
		}
	}
	at = snprintf(line, sizeof(line), "fps: ... threads by CPU (ms in %.1f s, user+system, *: the last committer; metal_thread_cpu=0 turns this off):", span);
	for (unsigned r = 0; r < n; r++) {
		if (r >= 8 || now[r].d < 1000000) {
			others += now[r].d;
			othersN++;
			continue;
		}
		if (at < (int)sizeof(line) - 96) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s%s tid %llu pri %d %.0f,", now[r].tid == committer ? "*" : "",
				       now[r].name[0] != 0 ? now[r].name : "(unnamed)", (unsigned long long)now[r].tid, now[r].pri, now[r].d / 1e6);
		}
	}
	if (at < (int)sizeof(line) - 64) {
		snprintf(line + at, sizeof(line) - (size_t)at, " %u others %.0f; all %.0f\n", othersN, others / 1e6, all / 1e6);
	}
	hm_print("%s", line);
#undef HM_TCPU
}

/* one buffer done (GPU seconds, commit-to-completion seconds, what it held) or one frame presented (present set) */
static void
hm_fps_note(BOOL present, double gpu, double latency, hakios_metal_cb *cb)
{
	const bool hold = hm_print_defer_on();
	double windowSpan = 0;   /* (set when this call made a window's report: the thread line follows it, after the lock) */

	if (!hm_fps_on()) {
		return;
	}
	const double now = hm_now();
	pthread_mutex_lock(&hm_fps.lock);
	if (hold) hm_print_hold();
	if (hm_fps.since == 0) {
		hm_fps.since = now;
	}
	if (present) {
		hm_fps.presents++;
	} else {
		hm_fps.buffers++;
		hm_fps.gpu += gpu;
		hm_fps.latency += latency;
		hm_fps.latencyMax = MAX(hm_fps.latencyMax, latency);
		hm_fps.sinceFrameLatencyMax = MAX(hm_fps.sinceFrameLatencyMax, latency);
		if (cb != NULL) {
			unsigned passes = 0, draws = 0, dispatches = 0, copies = 0, clears = 0;

			hakios_metal_cb_counts(cb, &passes, &draws, &dispatches, &copies, &clears);
			hm_fps.passes += passes + copies + clears + dispatches;
			hm_fps.draws += draws;
			hm_fps.dispatches += dispatches;
			hm_fps.copies += copies + clears;
			{
				unsigned gp = 0, tl = 0;

				hakios_metal_cb_gmem_counts(cb, &gp, &tl);
				hm_fps.gmemPasses += gp;
				{
					unsigned long long lb = 0, sb = 0, ssb = 0;
					unsigned sp = 0;

					hakios_metal_cb_gmem_bytes(cb, &lb, &sb, &sp, &ssb);
					hm_fps.gmemLoad += lb;
					hm_fps.gmemStore += sb;
					hm_fps.splitPasses += sp;
					hm_fps.splitStore += ssb;
				}
				{
					unsigned bn = 0;
					int ok = 1;

					hakios_metal_cb_binning(cb, &bn, &ok);
					hm_fps.binnedPasses += bn;
					if (!ok) hm_fps.binningOff = YES;
				}
				hm_fps.tiles += tl;
				if (hm_msaa_max() > 1) {
					/* metal_msaa: proof on the phone that the path runs -- the first buffer with a multisample GMEM pass or a resolve says so,
					 * then every 512th; msaa_gmem is the passes drawn in tiles, tile_resolves the attachments the tiles resolved (the samples
					 * never stored), blit_resolves those left to the 2D engine (a format the event blit cannot, or a sysmem pass) */
					static unsigned long msaa_gmem, msaa_tile, msaa_blit, msaa_seen;
					unsigned mp = 0, tr = 0, rb = 0;

					hakios_metal_cb_msaa_counts(cb, &mp, &tr, &rb);
					msaa_gmem += mp;
					msaa_tile += tr;
					msaa_blit += rb;
					if ((mp | tr | rb) != 0 && (msaa_seen++ & 511) == 0) {
						hm_print("msaa: %lu multisample GMEM passes, %lu attachments resolved in the tiles, %lu resolved by the 2D engine so far (this buffer: %u, %u, %u)%s%s\n",
							 msaa_gmem, msaa_tile, msaa_blit, mp, tr, rb, mp == 0 && hakios_metal_cb_gmem_refusal(cb)[0] != 0 ? "; not in GMEM: " : "",
							 mp == 0 ? hakios_metal_cb_gmem_refusal(cb) : "");
					}
				}
				if (hakios_metal_cb_gmem_refusal(cb)[0] != 0) {
					strlcpy(hm_fps.gmemWhy, hakios_metal_cb_gmem_refusal(cb), sizeof(hm_fps.gmemWhy));
				}
			}
			/* (diagnostic, metal_fps=passes) every pass of one command buffer in 200 that took the GPU 4 ms or more: what a
			 * frame in motion is made of, pass by pass */
			{
				static int passesOn = -1;
				static unsigned seen;
				if (passesOn < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					passesOn = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=passes") != NULL;
				}
				int n = passesOn ? hakios_metal_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL) : 0;
				double total = 0, us;
				unsigned kind, width, height, draws;
				for (int i = 0; i < n; i++) {
					hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					total += us;
				}
				if (n > 0 && total >= 4000 && seen++ % 200 == 0) {
					hm_print("passes: %d passes, %.2f ms on the GPU\n", n, total / 1e3);
					for (int i = 0; i < n; i++) {
						hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
						unsigned attached = 0, touched = 0;
						hakios_metal_cb_pass_attachments(cb, (unsigned)i, &attached, &touched);
						hm_print("passes:   %2d kind %u %ux%u draws %u tiles %d attached %#x touched %#x %.3f ms\n", i, kind, width, height,
							 draws, hakios_metal_cb_pass_tiles(cb, (unsigned)i), attached, touched, us / 1e3);
					}
				}
			}
			/* the draws of the slowest pass over 20 ms, once a period: what a heavy frame is made of */
			/* (and with metal_fps=timeline every pass of a few draws over 8 ms, 15 of them: a few draws that cost so much
			 * are a shader's doing, not the pass's) */
			static unsigned fewShown;
			if (hm_fps_draws() && (!hm_fps.heavyShown || hm_timeline_on())) {
				unsigned slow = 0, kind, width, height, draws, slowDraws = 0;
				double slowUs = 0, us;
				int n = hakios_metal_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL);

				for (int i = 0; i < n; i++) {
					hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					if (us > slowUs) slowUs = us, slow = (unsigned)i, slowDraws = draws;
				}
				const BOOL few = hm_timeline_on() && slowUs > 8000 && slowDraws <= 20 && fewShown < 15;
				fewShown += few ? 1 : 0;
				/* (metal_fps=mainpass: the draws of a pass of 40 draws or more over 4 ms, 6 of them -- a frame in motion's
				 * full-screen pass, which is under the 20 ms a heavy pass is shown from) */
				static int mainOn = -1;
				static unsigned mainShown;
				if (mainOn < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					mainOn = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=mainpass") != NULL;
				}
				const BOOL main = mainOn && slowUs > 4000 && slowDraws >= 40 && mainShown < 6;
				mainShown += main ? 1 : 0;
				/* (boot-arg metal_heavy_ms=N: a heavy pass from N ms, not 20) */
				static double heavyUs = -1;
				if (heavyUs < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					const char *at;

					heavyUs = 20000;
					if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_heavy_ms=")) != NULL) {
						heavyUs = atoi(at + strlen("metal_heavy_ms=")) * 1000.0;
					}
				}
				if ((slowUs > heavyUs && !hm_fps.heavyShown) || few || main) {
					hm_fps.heavyShown = YES;
					hm_print("fps: ... a heavy pass, %.1f ms%s%s; its draws:\n", slowUs / 1e3,
						 hakios_metal_cb_pass_sysmem_why(cb, slow)[0] != 0 ? ", in sysmem: " : "", hakios_metal_cb_pass_sysmem_why(cb, slow));
					for (unsigned i = 0;; i++) {
						const char *name = NULL;
						unsigned pass, area[4];
						double dus = 0;

						if (hakios_metal_cb_draw_place(cb, i, &pass, area) <= (int)i || hakios_metal_cb_draw_time(cb, i, &name, &dus) <= (int)i) {
							break;
						}
						if (pass == slow) {
							hm_print("fps: ...   %s %.0f us over %ux%u at (%u,%u)\n", name, dus, area[2] - area[0] + 1, area[3] - area[1] + 1, area[0], area[1]);
						}
					}
				}
			}
			/* (metal_fps=draws: the draws of a sysmem pass of 4 draws or fewer over 0.5 ms, 24 such passes -- one draw that
			 * costs a millisecond is its shader's doing or its size's) */
			static unsigned lightShown;
			if (hm_fps_draws() && lightShown < 24) {
				const int n = hakios_metal_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL);
				for (int p = 0; p < n && lightShown < 24; p++) {
					unsigned kind, width, height, draws;
					double us;

					hakios_metal_cb_pass_time(cb, (unsigned)p, &kind, &width, &height, &draws, &us);
					if (draws == 0 || draws > 4 || us < 500 || hakios_metal_cb_pass_tiles(cb, (unsigned)p) > 0) continue;
					lightShown++;
					hm_print("fps: ... a light pass %d of %u draws, %ux%u, %.2f ms; its draws:\n", p, draws, width, height, us / 1e3);
					for (unsigned i = 0;; i++) {
						const char *name = NULL;
						unsigned pass, area[4];
						double dus = 0;

						if (hakios_metal_cb_draw_place(cb, i, &pass, area) <= (int)i || hakios_metal_cb_draw_time(cb, i, &name, &dus) <= (int)i) {
							break;
						}
						if (pass == (unsigned)p) {
							hm_print("fps: ...   %s %.0f us over %ux%u at (%u,%u)\n", name, dus, area[2] - area[0] + 1, area[3] - area[1] + 1,
								 area[0], area[1]);
						}
					}
				}
			}
			for (unsigned i = 0; hm_fps_draws(); i++) {
				const char *name = NULL;
				double us = 0;
				int k;

				if (hakios_metal_cb_draw_time(cb, i, &name, &us) <= (int)i || name == NULL) {
					break;
				}
				for (k = 0; k < 48 && hm_fps.programs[k].name[0] != 0 && strcmp(hm_fps.programs[k].name, name) != 0; k++) {
				}
				if (k == 48) {
					continue;
				}
				if (hm_fps.programs[k].name[0] == 0) {
					strlcpy(hm_fps.programs[k].name, name, sizeof(hm_fps.programs[k].name));
				}
				hm_fps.programs[k].count++;
				hm_fps.programs[k].us += us;
				{
					unsigned pass, area[4];

					if (hakios_metal_cb_draw_place(cb, i, &pass, area) > (int)i && area[2] >= area[0] && area[3] >= area[1]) {
						const double px = (area[2] - area[0] + 1.0) * (area[3] - area[1] + 1.0);
						hm_fps.programs[k].px += px;
						if (px >= 740000) hm_fps.programs[k].big++;   /* (half of an 828x1792 screen or more) */
					}
				}
			}
			/* metal_fps=timeline: a heavy buffer's every pass, the first 80 such buffers (metal_timeline_from=SECONDS: from
			 * so long after the first buffer timed, past the lock screen's say) */
			static unsigned heavyListed, listMost = 80;
			static double listFrom = -1, listOver = 0.015;
			if (listFrom < 0) {
				char args[1024] = "";
				size_t size = sizeof(args) - 1;
				const char *at;

				listFrom = hm_now();
				if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_timeline_from=")) != NULL) {
					listFrom += atoi(at + strlen("metal_timeline_from="));
				}
				/* (metal_timeline_ms=N: a buffer is heavy from N ms of commit to completion, not 15; metal_timeline_n=N: N
				 * buffers listed, not 80) */
				if ((at = strstr(args, "metal_timeline_ms=")) != NULL) listOver = atoi(at + strlen("metal_timeline_ms=")) / 1e3;
				if ((at = strstr(args, "metal_timeline_n=")) != NULL) listMost = (unsigned)atoi(at + strlen("metal_timeline_n="));
			}
			const BOOL listAll = gpu > listOver && heavyListed < listMost && hm_timeline_on() && hm_now() >= listFrom;
			NSMutableString *all = listAll ? [NSMutableString string] : nil;

			heavyListed += listAll ? 1 : 0;
			double cbPassUs = 0, cbGapUs = 0;
			unsigned cbPasses = 0;
			for (unsigned i = 0;; i++) {
				unsigned kind, width, height, draws;
				double us;

				if (hakios_metal_cb_pass_time(cb, i, &kind, &width, &height, &draws, &us) <= (int)i) {
					/* a buffer that took 50 ms or more from commit to completion: how much of that its passes account for. The rest -- before
					 * the first pass began, between passes, after the last -- is the GPU doing something else (another process's
					 * submission ahead of it in the one ring), the kernel's wait, or the commit's own delay: the number that tells a
					 * heavy buffer from one that waited */
					/* (a buffer with no timed pass -- a blit, a compute, a pass the GPU's timestamps do not cover -- has the line too, with
					 * its own count of 200: the interrupt-to-waiter time is the same measure for it) */
					if (latency > 0.05) {
						static unsigned slowTold, slowTold0;

						if (cbPasses != 0 ? slowTold++ < 400 : slowTold0++ < 200) {
							hm_print("fps: ... SLOW CB at uptime %.3f s: commit to completion %.0f ms; its %u timed passes took %.1f ms on the GPU and %.1f ms "
								 "lay between them; %.0f ms of the rest is before its first pass or after its last (queued behind other work, or the commit's "
								 "and the wake-up's own delay)\n", hm_now(), latency * 1e3, cbPasses, cbPassUs / 1e3, cbGapUs / 1e3,
								 latency * 1e3 - cbPassUs / 1e3 - cbGapUs / 1e3);
							{
								double h[13];

								if (hakios_metal_cb_path(cb, h)) {
									hm_print("fps: ... SLOW CB path (ms): commit call to submission %.1f, to the driver call %.1f, the driver call %.1f "
										 "(in the kernel: lock and flush %.1f, ring write %.1f); ring to the core's start %.1f; the core %.1f; "
										 "its end to the interrupt %.1f; interrupt to the waiter %.1f; waiter to the handlers %.1f; in the ring ahead of it when given: %.0f, of "
										 "which another program's %.0f; the waiter was in the buffer before's completion work for %.1f ms of the interrupt-to-waiter time\n",
										 h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12]);
								}
							}
						}
					}
					/* (in pieces of 8 passes: the console cuts a line at 1023 bytes, and a buffer of CoreAnimation's
					 * has 37 passes) */
					if (all != nil) {
						NSArray *each = [all componentsSeparatedByString:@"|"];
						static unsigned listed;
						listed++;
						for (NSUInteger k = 1; k < [each count]; k += 8) {
							NSRange r = NSMakeRange(k, MIN((NSUInteger)8, [each count] - k));
							/* (done at US: the microseconds of mach_absolute_time the tl: lines use, as their M's done) */
							hm_print("timeline: buffer %u of %.1f ms on the GPU, done at %.0f, %lu passes, from %lu:%s\n", listed, gpu * 1e3,
								 hm_now() * 1e6, (unsigned long)[each count] - 1, (unsigned long)k - 1,
								 [[[each subarrayWithRange:r] componentsJoinedByString:@""] UTF8String]);
						}
						/* (with metal_fps=draws as well: every draw of a buffer of 20 passes or more -- an application
						 * opening or closing -- by pass, the first 12 such: a sysmem pass's draws timed, a GMEM pass's
						 * listed with 0) */
						static unsigned drawsListed;
						if (hm_fps_draws() && [each count] - 1 >= 20 && drawsListed < 12) {
							drawsListed++;
							for (unsigned d = 0;; d++) {
								const char *name = NULL;
								unsigned pass, area[4];
								double dus = 0;

								if (hakios_metal_cb_draw_time(cb, d, &name, &dus) <= (int)d || hakios_metal_cb_draw_place(cb, d, &pass, area) <= (int)d) {
									break;
								}
								hm_print("timeline: buffer %u pass %u: %.0f us over %ux%u: %.200s\n", listed, pass, dus,
									 area[2] - area[0] + 1, area[3] - area[1] + 1, name);
							}
						}
					}
					break;
				}
				if (all != nil) {
					unsigned attached = 0, touched = 0;
					hakios_metal_cb_pass_attachments(cb, i, &attached, &touched);

					[all appendFormat:@"| [%u %ux%u %ud%@ %.2f]", kind, width, height, draws,
							  hakios_metal_cb_pass_tiles(cb, i) > 0 ? [NSString stringWithFormat:@" %dt %#x/%#x",
														      hakios_metal_cb_pass_tiles(cb, i), attached, touched] : @"",
							  us / 1e3];
				}
				hm_fps.passUs += us;
				cbPassUs += us;
				cbGapUs += hakios_metal_cb_pass_gap(cb, i);
				cbPasses++;
				for (int k = 0; k < 4; k++) {
					if (us > hm_fps.slowest[k].us) {
						memmove(&hm_fps.slowest[k + 1], &hm_fps.slowest[k], (size_t)(3 - k) * sizeof(hm_fps.slowest[0]));
						hm_fps.slowest[k].kind = kind;
						hm_fps.slowest[k].width = width;
						hm_fps.slowest[k].height = height;
						hm_fps.slowest[k].draws = draws;
						hm_fps.slowest[k].tiles = (unsigned)MAX(hakios_metal_cb_pass_tiles(cb, i), 0);
						strlcpy(hm_fps.slowest[k].why, hakios_metal_cb_pass_sysmem_why(cb, i), sizeof(hm_fps.slowest[k].why));
						hakios_metal_cb_pass_detail(cb, i, hm_fps.slowest[k].detail, sizeof(hm_fps.slowest[k].detail));
						hm_fps.slowest[k].us = us;
						if (us > hm_fps.hitchSlowUs) {
							hm_fps.hitchSlowUs = us;
							snprintf(hm_fps.hitchSlow, sizeof(hm_fps.hitchSlow), "%.1f ms: %s", us / 1e3, hm_fps.slowest[k].detail);
						}
						break;
					}
				}
			}
		}
	}
	if (now - hm_fps.since >= 2.0) {
		const double span = now - hm_fps.since;

		hm_fps_fold_draws();   /* (metal_fps_lockfree: the draws' atomic counters into hm_fps; nothing with it off) */
		windowSpan = span;

		const double per = hm_fps.buffers ? (double)hm_fps.buffers : 1.0;

		hm_print("fps: %.1f frames/s over %.1f s (%u presented, %u command buffers); GPU busy %.0f ms (%.0f%%), -commit on the "
			 "caller's thread %.0f ms, commit to completion %.1f ms on average, %.1f at most; a buffer holds %.1f passes "
			 "(each with its flush and wait for idle), %.1f draws, %.1f dispatches, %.1f copies or clears; %.1f passes in GMEM "
			 "(%.1f tiles)\n",
			 hm_fps.presents / span, span, hm_fps.presents, hm_fps.buffers, hm_fps.gpu * 1e3, 100.0 * hm_fps.gpu / span,
			 hm_fps.commit * 1e3, hm_fps.buffers ? hm_fps.latency * 1e3 / hm_fps.buffers : 0.0, hm_fps.latencyMax * 1e3,
			 hm_fps.passes / per, hm_fps.draws / per, hm_fps.dispatches / per, hm_fps.copies / per, hm_fps.gmemPasses / per,
			 hm_fps.tiles / per);
		if (hm_fps.gmemPasses != 0) {
			hm_print("fps: ... GMEM passes binned by the hardware (VSC): %u of %.0f in this window; binning %s\n", hm_fps.binnedPasses,
				 hm_fps.gmemPasses * 1.0, hm_fps.binningOff ? "TURNED OFF for the queue by a visibility stream overrun: every draw is replayed in every tile" : "on");
			hm_fps.binnedPasses = 0;
			hm_print("fps: ... GMEM traffic in this window: %.1f MB loaded, %.1f MB stored by the tiles; %u split passes (a draw the tiles could not replay) stored %.1f MB of that\n",
				 hm_fps.gmemLoad / 1e6, hm_fps.gmemStore / 1e6, hm_fps.splitPasses, hm_fps.splitStore / 1e6);
			hm_fps.gmemLoad = hm_fps.gmemStore = hm_fps.splitStore = 0;
			hm_fps.splitPasses = 0;
		}
		{
			static unsigned windows;

			hm_frame_pacing("this window", hm_fps.frameBins, hm_fps.frames, hm_fps.frameWorst);
			{
				const struct fs_figure vw = fs_view(&hm_fps.fsWin, &hm_fps.fs);

				hm_frame_pacing_tails("this window", &vw);
			}
			if (++windows % 5 == 0) {
				const struct fs_figure va = fs_view(&hm_fps.fsAll, &hm_fps.fs);

				hm_frame_pacing("the run so far", hm_fps.frameBinsAll, hm_fps.framesAll, hm_fps.frameWorstAll);
				hm_frame_pacing_tails("the run so far", &va);
			}
		}
		if (hm_fps.gapsOnTime + hm_fps.gapsLate + hm_fps.gapsStall != 0) {
			hm_print("fps: ... gaps between commits while something moves: %u on time (20 ms at most), %u a frame late (to 50 ms), "
				 "%u stalls (past 50); a buffer made to committed %.1f ms on average, %.1f at most; %u held for an event; "
				 "%u waits for completion, %.0f ms in them; %u draw calls, %.0f us of ours each (%.0f of them the core's)\n",
				 hm_fps.gapsOnTime, hm_fps.gapsLate, hm_fps.gapsStall, hm_fps.encode * 1e3 / per, hm_fps.encodeMax * 1e3, hm_fps.held,
				 hm_fps.waits, hm_fps.waited * 1e3, hm_fps.drawCalls, hm_fps.drawCalls ? hm_fps.drawCpu * 1e6 / hm_fps.drawCalls : 0.0,
				 hm_fps.drawCalls ? hm_fps.coreCpu * 1e6 / hm_fps.drawCalls : 0.0);
		}
		if (hm_compress_rt_ok() || hm_ubwc_rt_made != hm_ubwc_rt_reported) {
			const unsigned made = __atomic_load_n(&hm_ubwc_rt_made, __ATOMIC_RELAXED);

			hm_print("fps: ... UBWC render targets (metal_ubwc_rt=%d): %u made compressed (%u in these %.1f s), %u made linear after "
				 "all\n", hm_compress_rt_ok() ? 1 : 0, made, made - hm_ubwc_rt_reported, span,
				 __atomic_load_n(&hm_ubwc_rt_linear, __ATOMIC_RELAXED));
			hm_ubwc_rt_reported = made;
		}
		if (hm_rt8_on()) {
			const unsigned a = __atomic_load_n(&hm_rt8_stored[0], __ATOMIC_RELAXED), b = __atomic_load_n(&hm_rt8_stored[1], __ATOMIC_RELAXED);
			unsigned k = 0;
			char reasons[160] = "";

			for (unsigned i = 0; i < 5; i++) {
				const unsigned c = __atomic_load_n(&hm_rt8_excluded[i], __ATOMIC_RELAXED);

				k += c;
				if (c != 0) snprintf(reasons + strlen(reasons), sizeof(reasons) - strlen(reasons), "%s%s %u", reasons[0] ? ", " : "", hm_rt8_why[i], c);
			}
			hm_print("fps: ... rt8: %u textures stored as 8-bit (fmt115 %u, fmt65 %u), %u excluded (%s)\n", a + b, a, b, k, k ? reasons : "none");
		}
		static uint64_t hm_memoryless_gmem_reported, hm_memoryless_scratch_reported;
		uint64_t scratches = 0, gmem_only = 0, not_moved = 0, not_allocated = 0;

		/* (every window in which a texture was made, a pass kept one in its tiles, or a scratch was bound: the totals since the process began) */
		if (hm_memoryless_real()) hakios_metal_memoryless_stats(&scratches, &gmem_only, &not_moved, &not_allocated);
		if (hm_memoryless_real() && (__atomic_load_n(&hm_memoryless_made_real, __ATOMIC_RELAXED) != hm_memoryless_reported ||
					     gmem_only != hm_memoryless_gmem_reported || scratches != hm_memoryless_scratch_reported)) {
			hm_memoryless_gmem_reported = gmem_only;
			hm_memoryless_scratch_reported = scratches;
			hm_memoryless_reported = __atomic_load_n(&hm_memoryless_made_real, __ATOMIC_RELAXED);
			hm_print("fps: ... memoryless (metal_memoryless=1): %u textures made with no memory, %llu attachments kept in tiles alone (%.1f MB of tile "
				 "loads and stores not moved, %.1f MB not allocated), %llu scratch buffers bound for sysmem passes\n", hm_memoryless_reported,
				 (unsigned long long)gmem_only, not_moved / 1e6, not_allocated / 1e6, (unsigned long long)scratches);
		}
		if (memcmp(hm_layouts_made, hm_layouts_reported, sizeof(hm_layouts_made)) != 0) {
			hm_print("fps: ... textures made by layout: %u UBWC 8-bit, %u UBWC fp16 | linear: %u small, %u mipped, %u not 2D, %u large 2D unmipped "
				 "(metal_ubwc_half=%d)\n", hm_layouts_made[0], hm_layouts_made[1], hm_layouts_made[2], hm_layouts_made[3], hm_layouts_made[4],
				 hm_layouts_made[5], hm_boot_arg_set("metal_ubwc_half=0") ? 0 : 1);
			memcpy(hm_layouts_reported, hm_layouts_made, sizeof(hm_layouts_made));
			hm_report_linear();
		}
		if (hm_sampling()) hm_sample_report();
		if (hm_timeline_on() && hm_fps.sampledBytes[0] + hm_fps.sampledBytes[1] + hm_fps.sampledBytes[2] + hm_fps.sampledBytes[3] + hm_fps.sampledBytes[4] +
		    hm_fps.sampledBytes[5] > 0) {
			hm_print("fps: ... textures bound to draws (MB, by their size): surfaces %.0f, shared %.0f, over buffers %.0f, private %.0f, memoryless %.0f, "
				 "compressed %.0f\n",
				 hm_fps.sampledBytes[0] / 1e6, hm_fps.sampledBytes[1] / 1e6, hm_fps.sampledBytes[2] / 1e6, hm_fps.sampledBytes[3] / 1e6,
				 hm_fps.sampledBytes[4] / 1e6, hm_fps.sampledBytes[5] / 1e6);
			memset(hm_fps.sampledBytes, 0, sizeof(hm_fps.sampledBytes));
			for (unsigned k = 0; k < 16 && hm_fps.bySize[k].bytes != 0; k++) {
				hm_print("fps: ... sampled: %ux%u origin %u: %.0f MB\n", hm_fps.bySize[k].w, hm_fps.bySize[k].h, hm_fps.bySize[k].origin,
					 hm_fps.bySize[k].bytes / 1e6);
			}
			memset(hm_fps.bySize, 0, sizeof(hm_fps.bySize));
		}
		{
			unsigned made, reused;
			unsigned long long bytes;

			hakios_metal_buffer_counts(&made, &reused, &bytes);
			hm_print("fps: ... buffers: %u made (%llu KB), %u taken again from the pool; memoryless textures: %u new, %u over kept memory, "
				 "%u given up and kept, %u freed\n", made, bytes >> 10, reused, hm_memoryless_stat.made, hm_memoryless_stat.again,
				 hm_memoryless_stat.kept, hm_memoryless_stat.freed);
			memset(&hm_memoryless_stat, 0, sizeof(hm_memoryless_stat));
			{
				const unsigned used = __atomic_exchange_n(&hm_spec_used, 0, __ATOMIC_RELAXED), fell = __atomic_exchange_n(&hm_spec_fallback, 0, __ATOMIC_RELAXED);

				if (used + fell != 0) {
					hm_print("fps: ... uber shader draws: %u on a program specialised for their buffer, %u on the uber shader itself (%.0f%%; its draws "
						 "cost several times: 3 to 8 ms against tens of us in earlier runs)\n", used, fell, 100.0 * fell / (used + fell));
				}
			}
			{
				unsigned why[5], compiled, folds, inDraw;
				uint64_t waitNs, waitMax, compNs, compMax, foldNs, foldMax, drawNs, drawMax;

				for (unsigned i = 0; i < 5; i++) why[i] = __atomic_exchange_n(&hm_spec_why[i], 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&hm_spec_stat.lock);
				compiled = hm_spec_stat.compiled, folds = hm_spec_stat.folds, inDraw = hm_spec_stat.inDraw;
				waitNs = hm_spec_stat.waitNs, waitMax = hm_spec_stat.waitMax, compNs = hm_spec_stat.compNs, compMax = hm_spec_stat.compMax;
				foldNs = hm_spec_stat.foldNs, foldMax = hm_spec_stat.foldMax, drawNs = hm_spec_stat.drawNs, drawMax = hm_spec_stat.drawMax;
				hm_spec_stat.compiled = hm_spec_stat.folds = hm_spec_stat.inDraw = 0;
				hm_spec_stat.waitNs = hm_spec_stat.waitMax = hm_spec_stat.compNs = hm_spec_stat.compMax = 0;
				hm_spec_stat.foldNs = hm_spec_stat.foldMax = hm_spec_stat.drawNs = hm_spec_stat.drawMax = 0;
				pthread_mutex_unlock(&hm_spec_stat.lock);
				if (why[3] + why[4] != 0) {
					/* (a line of its own: the one below is compared with earlier runs as it is) */
					hm_print("fps: ... uber shader fallbacks before the bytes are read: %u with no buffer at the binding that chooses, %u with it "
						 "shorter than the bytes that choose (or no contents)\n", why[3], why[4]);
				}
				if (why[0] + why[1] + why[2] + compiled + folds + inDraw != 0) {
					hm_print("fps: ... uber shader fallbacks: %u with the bytes that choose not known yet, %u while their program compiled, %u past "
						 "64 contents; %u programs compiled behind the draws (%.1f ms queued on average, %.1f at most; %.1f ms compiling, %.1f at "
						 "most), %u in a draw (metal_specsync: %.1f ms on average, %.1f at most); %u folds found (%.0f ms on average, %.0f at most)\n",
						 why[0], why[1], why[2], compiled, compiled ? waitNs / 1e6 / compiled : 0.0, waitMax / 1e6,
						 compiled ? compNs / 1e6 / compiled : 0.0, compMax / 1e6, inDraw, inDraw ? drawNs / 1e6 / inDraw : 0.0, drawMax / 1e6,
						 folds, folds ? foldNs / 1e6 / folds : 0.0, foldMax / 1e6);
				}
			}
			{
				unsigned long long hits, misses, trimmed, cachedKb;

				unsigned long long lowMs, episodes, minFreeMb, trimKb, topSize[3], topCount[3];
				char top[160] = "", minFree[32] = "? (no sample)";
				size_t at = 0;

				hakios_metal_texture_pool_counts(&hits, &misses, &trimmed, &cachedKb);
				hakios_metal_memory_report(&lowMs, &episodes, &minFreeMb, &trimKb);
				hakios_metal_fresh_top(topSize, topCount);
				if (minFreeMb != ~0ULL) snprintf(minFree, sizeof(minFree), "%llu MB", minFreeMb);
				for (unsigned t = 0; t < 3 && topSize[t] != 0 && at < sizeof(top); t++) {
					int n = snprintf(top + at, sizeof(top) - at, "%s%llu KB x%llu", t ? ", " : "", topSize[t] >> 10, topCount[t]);

					if (n < 0) break;
					at += (size_t)n;
				}
				unsigned long long deferred, pendMax;

				hakios_metal_async_free_deferred(&deferred, &pendMax);
				hm_print("fps: ... texture memory cache (metal_tex_pool=0 turns it off; HAKIOS_METAL_TEXPOOL_MB 256, kept %d s): %llu textures "
					 "given memory that came back, %llu made afresh (a kernel call each), %llu let go, %llu KB held; memory short %.1f s of the "
					 "window in %llu episodes, fewest free %s, %llu KB thrown away by the memory-short trim (metal_memlow_hold=%u); "
					 "made afresh most: %s; frees deferred (metal_bo_async=0 off): %llu, max pending %.1f MB\n", 4, hits, misses, trimmed, cachedKb, lowMs / 1000.0, episodes, minFree, trimKb, hm_memlow_hold, top[0] ? top : "-", deferred, pendMax / 1048576.0);
			}
			{
				unsigned idles, flushes, waits;

				hakios_metal_tail_counts(&idles, &flushes, &waits);
				hm_print("fps: ... pass tails (metal_pass_sync=%u): %u waits for idle, %u flush events, %u waits for a flush's word encoded in these windows\n",
					 hm_pass_sync(), idles, flushes, waits);
			}
			hm_cache_notes();
			{
				unsigned given, shared, full, big, prefilled, refills;
				static long faults;
				struct rusage ru;
				long now = getrusage(RUSAGE_SELF, &ru) == 0 ? ru.ru_minflt : 0;

				hakios_metal_pool_counts(&given, &shared, &full, &big, &prefilled, &refills);
				hm_print("fps: ... buffer pool: %u given back, %u kept by another owner (not pooled), %u refused as the pool was full "
					 "(HAKIOS_METAL_POOL_MB, 128), %u of the made 1 MB or more; prefill (metal_pool_prefill=0 turns it off): %u slabs made ahead "
					 "by the pool's thread, %u asked for; page faults of the process in this window: %ld\n", given, shared, full, big,
					 prefilled, refills, now - faults);
				faults = now;
			}
			{
				unsigned long long hits, misses, evicted, kept;

				hakios_metal_pool_class_counts(&hits, &misses, &evicted, &kept);
				hm_print("fps: ... buffer pool classes (metal_pool_class=0 for powers of two): %llu hits, %llu misses, %llu evicted to fit the cap, "
					 "%.1f MB kept\n", hits, misses, evicted, kept / 1048576.0);
			}
			if (hm_prewarm_mb != 0) {
				unsigned long long texServed, poolServed, servedKb, heldKb;

				hakios_metal_prewarm_report(&texServed, &poolServed, &servedKb, &heldKb);
				hm_print("fps: ... prewarm (metal_prewarm=%u): %llu texture allocations and %llu buffers served by memory made ahead in this "
					 "window, %llu KB; %llu KB of texture memory still held for the first user\n", hm_prewarm_mb, texServed, poolServed,
					 servedKb, heldKb);
			}
			{
				unsigned long long hn, htotal, hmax;

				hakios_metal_handler_report(&hn, &htotal, &hmax);
				if (hn != 0) hm_print("fps: ... completion handlers: %llu buffers, fence to handlers done avg %.2f ms, max %.2f ms\n", hn,
						      (double)htotal / hn / 1e6, (double)hmax / 1e6);
			}
			{
				unsigned long long twinIn, twinBack, twinBytes;

				hakios_metal_twin_report(&twinIn, &twinBack, &twinBytes);
				if (twinIn + twinBack != 0) hm_print("fps: ... twin copies %llu in / %llu back, %.1f MB (compute on compressed textures, in this window)\n",
								     twinIn, twinBack, twinBytes / 1048576.0);
			}
			if (hm_async_free) {
				unsigned long long closes, bytes, qmax, inl;

				hakios_metal_async_free_report(&closes, &bytes, &qmax, &inl);
				hm_print("fps: ... async free (made buffers only; surface buffers stay inline; closes lag the release by the queue wait, memory-short ones inline): %llu closes, %.1f MB, queue max %llu, inline fallbacks %llu\n", closes, bytes / 1048576.0, qmax, inl);
			}
			{
				const unsigned empty = __atomic_exchange_n(&hm_empty_left_out, 0, __ATOMIC_RELAXED);

				if (empty != 0) hm_print("fps: ... empty draws left out (metal_skip_empty=0 encodes them): %u\n", empty);
			}
			if (hm_paths_stat.cut + hm_paths_stat.left + hm_paths_stat.asIs + hm_paths_stat.fills != 0) {
				hm_print("fps: ... paths: %u path_blit/path_clear cut to %u rectangles, %u left out, %u as they came; the whole mask marked "
					 "%u times (the last by %s)\n", hm_paths_stat.cut, hm_paths_stat.rects, hm_paths_stat.left, hm_paths_stat.asIs,
					 hm_paths_stat.fills, hm_paths_stat.fillBy[0] ? hm_paths_stat.fillBy : "-");
				memset(&hm_paths_stat, 0, sizeof(hm_paths_stat));
			}
		}
		if (hm_fps.drawCalls != 0) {
			char by[200] = "";
			size_t at = 0;

			for (unsigned c = 0; c < 8; c++) {
				if (hm_fps.drawsOn[c] != 0 && at < sizeof(by)) {
					at += (size_t)snprintf(by + at, sizeof(by) - at, " cpu%u %u at %.0f us", c, hm_fps.drawsOn[c], hm_fps.drawUsOn[c] / hm_fps.drawsOn[c]);
				}
			}
			hm_print("fps: ... draw calls by processor:%s (TPIDR_EL0 %#llx)\n", by, (unsigned long long)hm_fps.lastTpidr);
			{
				/* what the process asked of the kernel in this window, per draw call: faults, system calls, context switches, and the time
				 * the kernel spent for it (a draw that costs 50 us where the host's takes 1 is waiting for something, and this says what) */
				static struct task_events_info prevEv;
				static struct task_absolutetime_info prevAbs;
				struct task_events_info ev;
				struct task_absolutetime_info ab;
				mach_msg_type_number_t evN = TASK_EVENTS_INFO_COUNT, abN = TASK_ABSOLUTETIME_INFO_COUNT;

				if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &evN) == KERN_SUCCESS &&
				    task_info(mach_task_self(), TASK_ABSOLUTETIME_INFO, (task_info_t)&ab, &abN) == KERN_SUCCESS) {
					static mach_timebase_info_data_t tb;
					if (tb.denom == 0) mach_timebase_info(&tb);
					const double d = (double)hm_fps.drawCalls, ms = (double)tb.numer / tb.denom / 1e6;

					hm_print("fps: ... process per draw call (%u): %.2f faults, %.2f unix + %.2f mach system calls, %.2f context switches, "
						 "%.2f messages; this window: user %.0f ms, system %.0f ms (all threads)\n", hm_fps.drawCalls,
						 (ev.faults - prevEv.faults) / d, (ev.syscalls_unix - prevEv.syscalls_unix) / d, (ev.syscalls_mach - prevEv.syscalls_mach) / d,
						 (ev.csw - prevEv.csw) / d, (ev.messages_sent - prevEv.messages_sent) / d,
						 (double)(ab.total_user - prevAbs.total_user) * ms, (double)(ab.total_system - prevAbs.total_system) * ms);
					prevEv = ev;
					prevAbs = ab;
				}
			}
			{
				/* where the core's time went, per draw it counted (hakios_metal_draw_phases); "plugin" is ours outside the core */
				unsigned long long ph[32], freq = 0;
				const unsigned n = hakios_metal_draw_phases(ph, 32, &freq);
				char line[400] = "";
				size_t k = 0;

				if (n != 0 && n + 3 <= 32 && ph[n] != 0 && freq != 0) {
					const double per1 = 1e6 / (double)freq / (double)ph[n];
					double sum = 0;

					for (unsigned i = 0; i < n && k < sizeof(line); i++) {
						sum += (double)ph[i];
						if (ph[i] != 0) k += (size_t)snprintf(line + k, sizeof(line) - k, " %s %.1f,", hakios_metal_draw_phase_name(i), (double)ph[i] * per1);
					}
					hm_print("fps: ... draw cpu (us a draw, of %llu draws counted):%s core %.1f, plugin outside the core %.1f; %llu reads of "
						 "write-combined memory by the encoder (%llu bytes)\n", ph[n], line, sum * per1,
						 hm_fps.drawCpu * 1e6 / hm_fps.drawCalls - hm_fps.coreCpu * 1e6 / hm_fps.drawCalls, ph[n + 1], ph[n + 2]);
					/* DRAW-PLAN step 0 (a core of 16 phases or more): register words into the pass dedupe and kept, the program loads' words,
					 * stages (2 a draw) whose program group was the last draw's, CP-copied constant ranges; all per draw */
					if (n >= 16 && n + 10 <= 32)
						hm_print("fps: ... draw words (a draw, of %llu): reg in %.1f kept %.1f (%.0f%% dropped), program loads %.1f, same program "
							 "%.0f%% of stages, copied ranges %.2f\n", ph[n], (double)ph[n + 5] / (double)ph[n], (double)ph[n + 6] / (double)ph[n],
							 ph[n + 5] != 0 ? 100.0 - 100.0 * (double)ph[n + 6] / (double)ph[n + 5] : 0.0, (double)ph[n + 7] / (double)ph[n],
							 50.0 * (double)ph[n + 8] / (double)ph[n], (double)ph[n + 9] / (double)ph[n]);
				}
				/* metal_draw_timers=1: the draw's parts, us a draw, of the same read (the core's phases grouped by what they do:
				 * key = kGroups, groups = kStage (the GroupCache asks; their emit is in emit), bind = kPre + kDesc, consts = kRanges,
				 * emit = kEmit + kDedupe; other = the rest of the core and the plug-in outside the core). Needs metal_phases on for the core's part */
				if (hm_draw_timers() && n != 0 && n + 5 <= 32 && freq != 0 && hm_fps.drawCalls != 0) {
					static mach_timebase_info_data_t tb;
					uint64_t dt[hm_dt_parts];
					const double calls = hm_fps.drawCalls;
					double core[32], objc[hm_dt_parts], coreRest = 0, outside;

					if (tb.denom == 0) mach_timebase_info(&tb);
					for (int i = 0; i < hm_dt_parts; i++) dt[i] = __atomic_exchange_n(&hm_dt_ticks[i], 0, __ATOMIC_RELAXED);
					for (int i = 0; i < hm_dt_parts; i++) objc[i] = (double)dt[i] * tb.numer / tb.denom / 1e3 / calls;
					for (unsigned i = 0; i < n; i++) core[i] = (double)ph[i] * 1e6 / (double)freq / calls;
					for (unsigned i = 0; i < n; i++) if (i != 0 && i != 3 && i != 4 && i != 5 && i != 6 && i != 9 && i != 12 && i != 15) coreRest += core[i];   /* (15 piece: once in pre) */
					outside = hm_fps.drawCpu * 1e6 / calls - hm_fps.coreCpu * 1e6 / calls;
					hm_print("metal: draw parts (us/draw, %.0f draws): entry %.1f key %.1f bind %.1f groups %.1f (hit %.0f%%) consts %.1f emit %.1f "
						 "other %.1f\n", calls, objc[hm_dt_entry], objc[hm_dt_key] + core[3], objc[hm_dt_bind] + core[0] + core[6] + (n > 15 ? core[15] : 0),
						 core[4], ph[n + 3] != 0 ? 100.0 * (double)ph[n + 4] / (double)ph[n + 3] : 0.0, core[5], core[9] + core[12],
						 outside - objc[hm_dt_entry] - objc[hm_dt_key] - objc[hm_dt_bind] + coreRest);
				}
			}
			memset(hm_fps.drawsOn, 0, sizeof(hm_fps.drawsOn));
			memset(hm_fps.drawUsOn, 0, sizeof(hm_fps.drawUsOn));
		}
		if (hm_fps.slowest[0].us > 0) {
			static const char *const kinds[] = {"draw", "copy", "clear", "dispatch"};
			char line[1024];
			size_t n = 0;

			for (int k = 0; k < 4 && hm_fps.slowest[k].us > 0 && n < sizeof(line) - 1; k++) {
				char tiles[128] = "";

				if (hm_fps.slowest[k].tiles != 0) {
					snprintf(tiles, sizeof(tiles), " in %u tiles", hm_fps.slowest[k].tiles);
				} else if (hm_fps.slowest[k].kind == 0 && hm_fps.slowest[k].why[0] != 0) {
					/* (why it stayed in sysmem: SpringBoard's "home" pass, 1127x2438 and 33 draws, did with no reason seen) */
					snprintf(tiles, sizeof(tiles), " in sysmem (%s)", hm_fps.slowest[k].why);
				}
				n += (size_t)snprintf(line + n, sizeof(line) - n, "%s %s %ux%u%s%u%s %.2f ms", k ? ";" : "",
						      kinds[hm_fps.slowest[k].kind & 3], hm_fps.slowest[k].width, hm_fps.slowest[k].height,
						      hm_fps.slowest[k].kind == 0 ? " draws " : " ", hm_fps.slowest[k].kind == 0 ? hm_fps.slowest[k].draws : 0,
						      tiles, hm_fps.slowest[k].us / 1e3);
				n = MIN(n, sizeof(line) - 1);   /* (snprintf says what it would have written: never past the line) */
			}
			hm_print("fps: ... passes timed by the GPU: %.0f ms in all; the slowest:%s\n", hm_fps.passUs / 1e3, line);
			for (int k = 0; k < 4 && hm_fps.slowest[k].us > 0; k++) {
				hm_print("fps: ... slow pass %d, %.2f ms: %s\n", k + 1, hm_fps.slowest[k].us / 1e3, hm_fps.slowest[k].detail);
			}
		}
		for (int shown = 0; shown < 8; shown++) {
			int best = -1;

			for (int k = 0; k < 48 && hm_fps.programs[k].name[0] != 0; k++) {
				if (hm_fps.programs[k].count != 0 && (best < 0 || hm_fps.programs[k].us > hm_fps.programs[best].us)) {
					best = k;
				}
			}
			if (best < 0) {
				break;
			}
			hm_print("fps: ... %s of %s: %u, %.2f ms on the GPU (%.0f us each; %u of half the screen or more, %.0f px a draw)\n",
				 strncmp(hm_fps.programs[best].name, "[bin", 4) == 0 ? "slow draws, one bin," : "draws", hm_fps.programs[best].name,
				 hm_fps.programs[best].count, hm_fps.programs[best].us / 1e3, hm_fps.programs[best].us / hm_fps.programs[best].count,
				 hm_fps.programs[best].big, hm_fps.programs[best].px / hm_fps.programs[best].count);
			hm_fps.programs[best].count = 0;
		}
		memset(hm_fps.programs, 0, sizeof(hm_fps.programs));
		hm_fps.heavyShown = NO;
		if (hm_fps.gmemWhy[0] != 0) {
			hm_print("fps: ... a pass left in sysmem: %s\n", hm_fps.gmemWhy);
			hm_fps.gmemWhy[0] = 0;
		}
		memset(hm_fps.slowest, 0, sizeof(hm_fps.slowest));
		hm_fps.passUs = 0;
		if (hm_fps.shadowIns + hm_fps.shadowOuts != 0) {
			hm_print("fps: ... surface copies on the processor: %u taken from their surfaces in %.0f ms, %u written back in %.0f ms\n",
				 hm_fps.shadowIns, hm_fps.shadowIn * 1e3, hm_fps.shadowOuts, hm_fps.shadowOut * 1e3);
		}
		hm_fps.passes = hm_fps.draws = hm_fps.dispatches = hm_fps.copies = hm_fps.gmemPasses = hm_fps.tiles = 0;
		hm_fps.shadowIn = hm_fps.shadowOut = 0;
		hm_fps.shadowIns = hm_fps.shadowOuts = 0;
		hm_fps.since = now;
		hm_fps.presents = hm_fps.buffers = 0;
		hm_fps.gpu = hm_fps.commit = hm_fps.latency = hm_fps.latencyMax = 0;
		hm_fps.gapsOnTime = hm_fps.gapsLate = hm_fps.gapsStall = hm_fps.held = 0;
		memset(hm_fps.frameBins, 0, sizeof(hm_fps.frameBins));
		hm_fps.frames = 0;
		hm_fps.frameWorst = 0;
		memset(&hm_fps.fsWin, 0, sizeof(hm_fps.fsWin));
		hm_fps.encode = hm_fps.encodeMax = hm_fps.waited = 0;
		hm_fps.waits = hm_fps.drawCalls = 0;
		hm_fps.drawCpu = hm_fps.coreCpu = 0;
	}
	pthread_mutex_unlock(&hm_fps.lock);
	if (hold) hm_print_release();   /* (metal_print_defer: what was printed under the lock, written now) */
	if (windowSpan > 0 && hm_thread_cpu_on()) hm_thread_cpu_report(windowSpan);
}

/* time spent copying a surface's rows into its copy (IN) or back (OUT) */
static void
hm_fps_shadow(BOOL in, double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	__atomic_fetch_add(&hm_shadow_copies, 1, __ATOMIC_RELAXED);
	pthread_mutex_lock(&hm_fps.lock);
	if (in) {
		hm_fps.shadowIn += seconds;
		hm_fps.shadowIns++;
	} else {
		hm_fps.shadowOut += seconds;
		hm_fps.shadowOuts++;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/*
 * boot-arg metal_fps=sample (a diagnostic): where a draw call's time goes on this phone, sampled. A thread of its own
 * stops the thread that is inside a draw call every 200 us, reads its program counter and lets it go on; the counts by
 * function (dladdr) are printed with metal_fps's lines. The host's run of the same encoding takes 5 us a draw where
 * this phone took 40 on a fast core, so the difference is something the host does not show.
 */
static volatile mach_port_t hm_sample_thread;   /* the thread inside a draw call, or 0 */
static uint64_t hm_samples[16384], hm_samplesBy[16384], hm_samplesBy2[16384];   /* the PC, and the first caller outside the system's libraries */
static volatile unsigned hm_sampled;

static BOOL
hm_sampling(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (strstr(args, "metal_fps=sample") != NULL || strstr(args, "metal_sample=1") != NULL);
	}
	return on != 0;
}

static void *
hm_sampler(void *unused)
{
	(void)unused;
	for (;;) {
		usleep(200);
		const mach_port_t t = hm_sample_thread;
		if (t == 0 || hm_sampled >= sizeof(hm_samples) / sizeof(hm_samples[0])) continue;
		if (thread_suspend(t) != KERN_SUCCESS) continue;
		arm_thread_state64_t st;
		mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
		if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS && hm_sample_thread == t) {
			/* (the frame chain, for the first return address in this plug-in: who called into the system) */
			static uintptr_t lo, hi;
			if (hi == 0) {
				Dl_info me;
				if (dladdr((const void *)hm_sampler, &me)) lo = (uintptr_t)me.dli_fbase, hi = lo + (64u << 20);
			}
			uint64_t by = 0, by2 = 0, fp = __darwin_arm_thread_state64_get_fp(st), lr = __darwin_arm_thread_state64_get_lr(st);
			if (lr >= lo && lr < hi) by = lr;
			for (int d = 0; d < 24 && by2 == 0 && fp != 0 && (fp & 7) == 0; d++) {
				const uint64_t *f = (const uint64_t *)fp;
				const uint64_t ret = f[1] & 0x0000007fffffffffull;
				if (ret >= lo && ret < hi && ret != by) {
					if (by == 0) by = ret;
					else by2 = ret;
				}
				fp = f[0];
			}
			hm_samplesBy[hm_sampled] = by;
			hm_samplesBy2[hm_sampled] = by2;
			hm_samples[hm_sampled++] = __darwin_arm_thread_state64_get_pc(st);
		}
		thread_resume(t);
	}
	return NULL;
}

/* the samples so far by function, the 12 most, into the log; then from nothing again */
static void
hm_sample_report(void)
{
	static struct { const char *name; unsigned count; } by[256];
	unsigned kinds = 0, total = hm_sampled;

	if (total == 0) return;
	for (unsigned i = 0; i < total; i++) {
		Dl_info info;
		const char *name = dladdr((const void *)hm_samples[i], &info) && info.dli_sname ? info.dli_sname : "?";
		/* (in the system's code: named by the caller of ours it was reached from) */
		static char named[256][160];
		Dl_info caller;
		if (hm_samplesBy[i] != 0 && (strcmp(name, "<redacted>") == 0 || strncmp(name, "mach_", 5) == 0 || strncmp(name, "_kernelrpc", 10) == 0) &&
		    dladdr((const void *)hm_samplesBy[i], &caller) && caller.dli_sname) {
			char buf[160];
			Dl_info caller2;
			const char *n2 = hm_samplesBy2[i] != 0 && dladdr((const void *)hm_samplesBy2[i], &caller2) && caller2.dli_sname ? caller2.dli_sname : "";
			snprintf(buf, sizeof(buf), "%.24s <- %.60s <- %.60s", name, caller.dli_sname, n2);
			unsigned k = 0;
			while (k < 256 && named[k][0] != 0 && strcmp(named[k], buf) != 0) k++;
			if (k < 256) {
				if (named[k][0] == 0) strlcpy(named[k], buf, sizeof(named[k]));
				name = named[k];
			}
		}
		unsigned k = 0;
		while (k < kinds && by[k].name != name && strcmp(by[k].name, name) != 0) k++;
		if (k == kinds) {
			if (kinds == 256) continue;
			by[kinds].name = name, by[kinds].count = 0, kinds++;
		}
		by[k].count++;
	}
	for (unsigned r = 0; r < 12 && r < kinds; r++) {
		unsigned best = r;
		for (unsigned k = r + 1; k < kinds; k++) if (by[k].count > by[best].count) best = k;
		const typeof(by[0]) t = by[r]; by[r] = by[best]; by[best] = t;
		hm_print("fps: ... sampled in draw calls: %4.1f%% %s\n", 100.0 * by[r].count / total, by[r].name);
	}
	hm_sampled = 0;
}

/* the driver's own time in a draw call (the plug-in's and the core's encoding), of the caller's thread */
static void
hm_fps_drew(double seconds, unsigned cpu)
{
	if (hm_fps_lockfree()) {
		const uint64_t ns = seconds > 0 ? (uint64_t)(seconds * 1e9) : 0;

		__atomic_fetch_add(&hm_draw_atomic.ns, ns, __ATOMIC_RELAXED);
		__atomic_fetch_add(&hm_draw_atomic.calls, 1, __ATOMIC_RELAXED);
		if (cpu < 8) {
			__atomic_fetch_add(&hm_draw_atomic.on[cpu], 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&hm_draw_atomic.onNs[cpu], ns, __ATOMIC_RELAXED);
		}
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.drawCpu += seconds;
	hm_fps.drawCalls++;
	if (cpu < 8) {
		hm_fps.drawsOn[cpu]++;
		hm_fps.drawUsOn[cpu] += seconds * 1e6;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* ...and of that, the core's (hakios_metal_cb_draw*) */
static void
hm_fps_core(double seconds)
{
	if (hm_fps_lockfree()) {
		__atomic_fetch_add(&hm_draw_atomic.coreNs, seconds > 0 ? (uint64_t)(seconds * 1e9) : 0, __ATOMIC_RELAXED);
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.coreCpu += seconds;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* time a client spent in -waitUntilCompleted: a renderer that waits there cannot draw its next frame meanwhile */
static void
hm_fps_waited(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.waited += seconds;
	hm_fps.waits++;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* a command buffer's life from its making to -commit (the client's encoding, ours included), and whether it was held
 * for an event it waits on */
/* The render thread's samples of one long frame (libhakios's hakios_rt_dump, waitstack=rt, in the same process): called with the
 * frame's start and end on the plug-in's clock, outside any lock. Looked up once; absent when libhakios is not loaded. */
static void
hm_rt_dump(double startSeconds, double endSeconds, const char *tag)
{
	static void (*dump)(uint64_t, uint64_t, const char *);
	static BOOL looked;
	static mach_timebase_info_data_t tb;

	if (!looked) {
		mach_timebase_info(&tb);
		dump = (void (*)(uint64_t, uint64_t, const char *))dlsym(RTLD_DEFAULT, "hakios_rt_dump");
		looked = YES;
	}
	if (dump == NULL || tb.numer == 0) return;
	dump((uint64_t)(startSeconds * 1e9 * tb.denom / tb.numer), (uint64_t)(endSeconds * 1e9 * tb.denom / tb.numer), tag);
}

/*
 * boot-arg waitstack=rt without metal_fps or ui_bench= (hm_rt_only_on; metal_rt=0: off): the window server's render-thread stacks of a
 * long frame (hm_rt_dump) no longer need the fps accounting. That needs hm_fps_on(), which also turns on the per-command-buffer
 * profiling (the GPU timestamps at hm_fps_on() in -commit and -completed) and so changes the timing under study; logs/015157-run.log
 * had waitstack=rt and no "hakios: rt" line for that reason (no metal_fps). Here only the frame boundaries are kept, from the commit
 * times alone (one clock read and one lock a commit, in backboardd only), by the rule hm_fps_commit uses: a new frame is a commit 3 ms
 * or more after the last; the frames of a moving screen (three in a row of 50 ms or less) of 45 ms to 250 ms are dumped, as the "lf" and
 * HITCH lines dump theirs (tag "N@UPTIME" ms, as theirs); a frame of 250 ms or more (a pause, or a freeze: the ring holds only the
 * last quarter second, what the render thread did just before the frame came) is dumped as "L<ms>@UPTIME", the first 30 of them.
 * hm_fps_on() runs this function's work itself (hm_fps_commit), so this does nothing then.
 */
static BOOL
hm_rt_only_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_window_server() && hm_boot_arg_set("waitstack=rt") && !hm_boot_arg_set("metal_rt=0") && !hm_fps_on() ? 1 : 0;
	return on != 0;
}

static void
hm_rt_commit(double now)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	static double lastCommit, lastFrame;
	static unsigned runLen, longSaid;
	static BOOL moving;
	double start = 0, frame = 0;
	BOOL dump = NO;
	char prefix = 0;

	os_unfair_lock_lock(&lock);
	if (lastCommit == 0 || now - lastCommit >= 0.003) {   /* a new frame */
		if (lastFrame != 0) {
			frame = now - lastFrame;
			start = lastFrame;
			if (frame >= 0.25) {
				moving = NO;
				runLen = 0;
				if (longSaid < 30) {
					longSaid++;
					dump = YES;
					prefix = 'L';
				}
			} else {
				if (moving && frame >= 0.045) {
					dump = YES;
					prefix = 'M';
				}
				if (frame <= 0.05) {
					if (++runLen >= 3) moving = YES;
				} else if (!moving) {
					runLen = 0;
				}
			}
		}
		lastFrame = now;
	}
	lastCommit = now;
	os_unfair_lock_unlock(&lock);
	if (dump) {
		struct timespec up;
		char tag[48];

		clock_gettime(CLOCK_MONOTONIC, &up);
		if (prefix == 'L') snprintf(tag, sizeof(tag), "L%.0f@%ld.%03d", frame * 1e3, (long)up.tv_sec, (int)(up.tv_nsec / 1000000));
		else snprintf(tag, sizeof(tag), "%.0f@%ld.%03d", frame * 1e3, (long)up.tv_sec, (int)(up.tv_nsec / 1000000));
		hm_rt_dump(start, now, tag);
	}
}

static void
hm_fps_encoded(double seconds, BOOL held)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.encode += seconds;
	if (seconds > hm_fps.encodeMax) hm_fps.encodeMax = seconds;
	hm_fps.held += held ? 1 : 0;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* boot-arg metal_lf=0 turns off the "lf" lines (on by default): each frame of 33 ms or more that is not a hitch, at most 400 a process */
static BOOL
hm_lf_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("metal_lf=0") ? 0 : 1;
	return on;
}

/* boot-arg metal_spike=1 (a diagnostic, default 0; needs metal_fps or ui_bench=): a SPIKE line for each command buffer of more than 16.6 ms
 * from being made to its completion, at most 800 a process: pipeline builds of the process meanwhile, encoding, the submit call, the
 * kernel's lock, the wait in the ring, the GPU, the wake of the waiter, GMEM and sysmem passes, surface copies by the processor (ms) */
static BOOL
hm_spike_on(void)
{
	static int on = -1;

	if (on < 0) on = hm_boot_arg_set("metal_spike=1") ? 1 : 0;
	return on != 0;
}

static void
hm_fps_commit(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	if (hm_thread_cpu_on()) {
		uint64_t tid = 0;

		pthread_threadid_np(NULL, &tid);
		__atomic_store_n(&hm_commit_tid, tid, __ATOMIC_RELAXED);
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.commit += seconds;
	{
		const double now = hm_now(), gap = now - hm_fps.lastCommit;

		if (hm_fps.lastCommit != 0 && gap < 0.25) {
			if (gap <= 0.020) hm_fps.gapsOnTime++;
			else if (gap <= 0.050) hm_fps.gapsLate++;
			else hm_fps.gapsStall++;
		}
		hm_fps.cbsSince++;
		if (hm_fps.lastCommit == 0 || gap >= 0.003) {
			/* a new frame (a frame is the commits within 3 ms of each other: the window server commits one buffer a layer tree
			 * and one more a pass of its own); the time since the last one's start. Counted only while the screen is moving: the
			 * first frame after a pause (a quarter of a second or more, or before three frames within 50 ms of each other) is the
			 * pause's end, not a slow frame -- counted as one it made the 1% low a measure of how often the screen rests */
			const double frame = now - hm_fps.lastFrame;
			const double frameStart = hm_fps.lastFrame;   /* (kept: the lock is let go for the render-thread dump) */
			const BOOL hadFrame = hm_fps.lastFrame != 0;
			unsigned hitchClass = 0;   /* for the second score: 1 IDLE, 2 COMPILE, 3 WAIT, 4 BLOCKED, 5 CPU of the breakdown below (0: not timed) */
			BOOL hitch = NO, lfLine = NO;   /* lfLine: a frame of 33 ms or more and not a hitch (metal_lf) */

			if (hm_fps.lastFrame != 0) {
				if (frame >= 0.25) {
					hm_bench_long(frame);
					hm_fps.moving = NO;
					hm_fps.runLen = 0;
				} else if (hm_fps.moving) {
					const unsigned bin = (unsigned)(frame * 2000.0) < 499 ? (unsigned)(frame * 2000.0) : 499;

					hm_fps.frameBins[bin]++;
					hm_fps.frameBinsAll[bin]++;
					hm_fps.frames++;
					hm_fps.framesAll++;
					if (frame > hm_fps.frameWorst) hm_fps.frameWorst = frame;
					if (frame > hm_fps.frameWorstAll) hm_fps.frameWorstAll = frame;
					hitch = frame >= 0.09995;   /* (a frame of 100.0 ms is one; > 0.1 left it out) */
					lfLine = !hitch && frame >= 0.033 && hm_lf_on();
					if (hm_bench_active) hm_bench_frame(frame, hitch);
				} else {
					hm_fps.idleFrames++;
				}
				if (frame < 0.25) {
					if (frame <= 0.05) {
						if (++hm_fps.runLen >= 3) hm_fps.moving = YES;
					} else if (!hm_fps.moving) {
						hm_fps.runLen = 0;
					}
				}
			}
			if (hitch) {
				/* a frame of more than 100 ms in the middle of movement: what the process did since the last frame began, to be put
				 * beside the log's own lines at that time (uptime and the clock) */
				unsigned long long buffers, kb, texMiss, stageMiss, hits, seed, misses, cms, lms, nc, sf, pf;
				struct timespec up;
				struct timeval tv;
				struct tm tmv;
				char clock_[16] = "";
				const unsigned pipelines = __atomic_load_n(&hm_pipelines_total, __ATOMIC_RELAXED);

				hakios_metal_activity(&buffers, &kb, &texMiss, &stageMiss);
				hakios_metal_compile_stats(&hits, &seed, &misses, &cms, &lms, &nc, &sf, &pf);
				clock_gettime(CLOCK_MONOTONIC, &up);
				gettimeofday(&tv, NULL);
				time_t secs = tv.tv_sec;
				if (localtime_r(&secs, &tmv) != NULL) strftime(clock_, sizeof(clock_), "%H:%M:%S", &tmv);
				char line[900];
				snprintf(line, sizeof(line),
					 "fps: ... HITCH: a frame of %.0f ms after %.0f ms of commits (at uptime %ld.%03d s, %s.%03d), %u command buffers since the last frame began, "
					 "longest commit to completion %.0f ms; since then %llu buffers made (%llu KB), %llu textures given memory afresh, %llu stages compiled, "
					 "%u pipelines built; slowest GPU pass %s",
					 frame * 1e3, gap * 1e3, (long)up.tv_sec, (int)(up.tv_nsec / 1000000), clock_, (int)(tv.tv_usec / 1000), hm_fps.cbsSince,
					 hm_fps.sinceFrameLatencyMax * 1e3, buffers - hm_fps.snapBuffers, kb - hm_fps.snapKb, texMiss - hm_fps.snapTexMiss,
					 stageMiss - hm_fps.snapStageMiss, pipelines - (unsigned)hm_fps.snapPipelines,
					 hm_fps.hitchSlowUs > 0 ? hm_fps.hitchSlow : "(none timed)");
				pthread_mutex_unlock(&hm_fps.lock);
				hm_print("%s\n", line);
				pthread_mutex_lock(&hm_fps.lock);
				{
					/* where the gap went: pipeline builds (compile + cache loads), the buffers' making-to-commit time (the client's encoding,
					 * ours included), waits in -waitUntilCompleted, the process's CPU against the wall time (CPU well under the gap: the
					 * process was blocked -- on a lock, a XPC reply, a drawable -- not working), this thread's own CPU, GPU */
					char line2[600];
					struct timespec pc, tc;
					const double procCpu = (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &pc), (double)pc.tv_sec + (double)pc.tv_nsec / 1e9);
					const double thrCpu = (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tc), (double)tc.tv_sec + (double)tc.tv_nsec / 1e9);
					const unsigned long long pipeNs = __atomic_load_n(&hm_pipe_ns, __ATOMIC_RELAXED);
					const unsigned cpipes = __atomic_load_n(&hm_compute_pipes, __ATOMIC_RELAXED);
					const double pipeMs = (double)(pipeNs - hm_fps.snapPipeNs) / 1e6;
					const double encMs = hm_fps.encode >= hm_fps.snapEncode ? (hm_fps.encode - hm_fps.snapEncode) * 1e3 : hm_fps.encode * 1e3,
						     waitMs = hm_fps.waited >= hm_fps.snapWaited ? (hm_fps.waited - hm_fps.snapWaited) * 1e3 : hm_fps.waited * 1e3;
					const double procMs = (procCpu - hm_fps.snapProcCpu) * 1e3, thrMs = (thrCpu - hm_fps.snapThreadCpu) * 1e3;
					const double loadMs = (double)lms - hm_fps.snapLoadMs, compMs = (double)cms - hm_fps.snapCompileMs;
					const double other = frame * 1e3 - pipeMs - waitMs;
					const char *verdict = pipeMs > 0.5 * frame * 1e3 ? "COMPILE" : waitMs > 0.5 * frame * 1e3 ? "WAIT" :
							      procMs < 0.4 * frame * 1e3 ? "BLOCKED" : "CPU";

					/* (the second score's class: a gap that held no client work is IDLE, not BLOCKED) */
					hitchClass = fs_idle_gap(buffers - hm_fps.snapBuffers, hm_fps.cbsSince, procMs, frame * 1e3) ? 1 :
						     pipeMs > 0.5 * frame * 1e3 ? 2 : waitMs > 0.5 * frame * 1e3 ? 3 : procMs < 0.4 * frame * 1e3 ? 4 : 5;

					snprintf(line2, sizeof(line2),
						 "fps: ... HITCH breakdown: %s: frame %.0f ms = pipelines %.1f (%u render, %u compute; compile %.1f, cache loads %.1f), "
						 "waitUntilCompleted %.1f, other %.1f; buffers made-to-commit %.1f; cpu: process %.1f, committing thread %.1f; longest commit-to-completion %.1f",
						 verdict, frame * 1e3, pipeMs, (unsigned)(pipelines - (unsigned)hm_fps.snapPipelines), cpipes - hm_fps.snapComputePipes,
						 compMs, loadMs, waitMs, other, encMs, procMs, thrMs, hm_fps.sinceFrameLatencyMax * 1e3);
					pthread_mutex_unlock(&hm_fps.lock);
					hm_print("%s\n", line2);
					{
						char tag[48];

						snprintf(tag, sizeof(tag), "H%.0f@%ld.%03d", frame * 1e3, (long)up.tv_sec, (int)(up.tv_nsec / 1000000));
						hm_rt_dump(frameStart, now, tag);   /* (unlocked, as the print) */
					}
					pthread_mutex_lock(&hm_fps.lock);
				}
			}
			if (lfLine) {
				/* "lf": a frame of 33 to 100 ms, its length and the uptime it ended at (the clock of the sbturn lines of inject.c) */
				static unsigned lfSaid;   /* per process: at most 400 */

				if (lfSaid < 400) {
					/* the HITCH breakdown's fields, the same values and verdict (counters kept anyway; no new measurement) */
					char lf[400];
					struct timespec lup, pc;
					const double procCpu = (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &pc), (double)pc.tv_sec + (double)pc.tv_nsec / 1e9);
					const double thrCpu = (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &pc), (double)pc.tv_sec + (double)pc.tv_nsec / 1e9);
					const unsigned long long pipeNs = __atomic_load_n(&hm_pipe_ns, __ATOMIC_RELAXED);
					const double pipeMs = (double)(pipeNs - hm_fps.snapPipeNs) / 1e6;
					const double waitMs = hm_fps.waited >= hm_fps.snapWaited ? (hm_fps.waited - hm_fps.snapWaited) * 1e3 : hm_fps.waited * 1e3;
					const double procMs = (procCpu - hm_fps.snapProcCpu) * 1e3, thrMs = (thrCpu - hm_fps.snapThreadCpu) * 1e3;
					const double other = frame * 1e3 - pipeMs - waitMs;
					const char *verdict = pipeMs > 0.5 * frame * 1e3 ? "COMPILE" : waitMs > 0.5 * frame * 1e3 ? "WAIT" :
							      procMs < 0.4 * frame * 1e3 ? "BLOCKED" : "CPU";
					char slow[16];   /* the slowest GPU pass timed since the last frame began, ms (the HITCH line's, without its name) */

					if (hm_fps.hitchSlowUs > 0) snprintf(slow, sizeof(slow), "%.1f", hm_fps.hitchSlowUs / 1e3);
					else snprintf(slow, sizeof(slow), "-");
					lfSaid++;
					clock_gettime(CLOCK_MONOTONIC, &lup);
					snprintf(lf, sizeof(lf), "fps: ... lf %.1f at %ld.%03d s cls %s wuc %.1f oth %.1f cpu %.1f/%.1f c2c %.1f cbs %u slow %s",
						 frame * 1e3, (long)lup.tv_sec, (int)(lup.tv_nsec / 1000000), verdict, waitMs, other, procMs, thrMs,
						 hm_fps.sinceFrameLatencyMax * 1e3, hm_fps.cbsSince, slow);
					pthread_mutex_unlock(&hm_fps.lock);
					hm_print("%s\n", lf);
					if (frame >= 0.045) {
						char tag[48];

						snprintf(tag, sizeof(tag), "%.0f@%ld.%03d", frame * 1e3, (long)lup.tv_sec, (int)(lup.tv_nsec / 1000000));
						hm_rt_dump(frameStart, now, tag);
					}
					pthread_mutex_lock(&hm_fps.lock);
				}
			}
			{
				unsigned long long buffers, kb, texMiss, stageMiss;

				hakios_metal_activity(&buffers, &kb, &texMiss, &stageMiss);
				hm_fps.snapBuffers = buffers, hm_fps.snapKb = kb, hm_fps.snapTexMiss = texMiss, hm_fps.snapStageMiss = stageMiss;
				hm_fps.snapPipelines = __atomic_load_n(&hm_pipelines_total, __ATOMIC_RELAXED);
				{
					struct timespec pc, tc;
					unsigned long long h_, s_, m_, c_, l_, n_, f_, p_;

					clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &pc);
					clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tc);
					hakios_metal_compile_stats(&h_, &s_, &m_, &c_, &l_, &n_, &f_, &p_);
					hm_fps.snapProcCpu = (double)pc.tv_sec + (double)pc.tv_nsec / 1e9;
					hm_fps.snapThreadCpu = (double)tc.tv_sec + (double)tc.tv_nsec / 1e9;
					hm_fps.snapEncode = hm_fps.encode;
					hm_fps.snapWaited = hm_fps.waited;
					hm_fps.snapLoadMs = (double)l_;
					hm_fps.snapCompileMs = (double)c_;
					hm_fps.snapPipeNs = __atomic_load_n(&hm_pipe_ns, __ATOMIC_RELAXED);
					hm_fps.snapComputePipes = __atomic_load_n(&hm_compute_pipes, __ATOMIC_RELAXED);
				}
				hm_fps.cbsSince = 0;
				hm_fps.sinceFrameLatencyMax = 0;
				hm_fps.hitchSlowUs = 0;
			}
			if (hadFrame) {
				/* the second score: this frame settles the one held before it (real if it follows within 34 ms, else an idle tail) */
				struct fs_out o;
				const unsigned step = hm_bench_active ? hm_bench_step + 1 : 0;   /* (0: no ui_bench step known) */

				fs_feed(&hm_fps.fs, frame, (unsigned long long)hitchClass | ((unsigned long long)step << 8), &o);
				fs_figure_add(&hm_fps.fsWin, &o);
				fs_figure_add(&hm_fps.fsAll, &o);
				if (hm_bench_active) {
					pthread_mutex_lock(&hm_bench_lock);
					if (hm_bench_active) {
						fs_figure_add(&hm_bench_fs, &o);
						hm_bench_fsHeld = hm_fps.fs.held ? hm_fps.fs.heldFrame : 0;
					}
					pthread_mutex_unlock(&hm_bench_lock);
				}
				if (o.resolved != 0 && o.resolvedFrame >= FS_HITCH) {
					static const char *const names[] = { "not timed", "IDLE", "COMPILE", "WAIT", "BLOCKED", "CPU" };
					const unsigned cls = (unsigned)(o.resolvedTag & 0xff) < 6 ? (unsigned)(o.resolvedTag & 0xff) : 0;
					const unsigned st = (unsigned)(o.resolvedTag >> 8);
					char line3[300], stepText[40];

					if (st != 0) snprintf(stepText, sizeof(stepText), "ui_bench step %u", st - 1);
					else snprintf(stepText, sizeof(stepText), "no ui_bench step");
					snprintf(line3, sizeof(line3), "fps: ... HITCH %s: a frame of %.0f ms, class %s, %s%s", o.resolved == 1 ? "real" : "idle tail",
						 o.resolvedFrame * 1e3, names[cls], stepText,
						 o.resolved == 1 ? " (the next frame followed within 34 ms)" : " (nothing followed within 34 ms: not scored, the movement is over)");
					pthread_mutex_unlock(&hm_fps.lock);
					hm_print("%s\n", line3);
					pthread_mutex_lock(&hm_fps.lock);
				}
			}
			hm_fps.lastFrame = now;
		}
		hm_fps.lastCommit = now;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* boot-arg metal_fps=timeline (a diagnostic): each command buffer of the first 400 after the 30th second, as when it was
 * made, committed and completed (ms of this process's clock) and what the GPU spent on it -- where a frame's time goes
 * between the client, the driver and the GPU */
static BOOL
hm_timeline_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=timeline") != NULL;
	}
	return on != 0;
}

/* boot-arg touch_lat=1 or touch_lat=2 (inject.c reads both: 2 is 1 and the touch events' own lines): "tl: M" lines of every command
 * buffer. (touch_lat=2 used to leave these out here, so a run with it had no made/committed/done lines.) */
static BOOL
hm_touch_lat_on(void)
{
	static int on = -1;

	if (on < 0) on = (hm_boot_arg_set("touch_lat=1") || hm_boot_arg_set("touch_lat=2")) ? 1 : 0;
	return on != 0;
}

/* whether a command buffer's made and committed times are taken: the fps/lf lines and HITCH logic (metal_fps or ui_bench=; the lf
 * lines and the HITCH breakdown, with hm_rt_dump, are inside them), the timeline and touch_lat. Without those, neither is read
 * (-GPUStartTime makes its own, lazily). */
static BOOL
hm_stamps_on(void)
{
	static int on = -1;

	if (on < 0) on = (hm_fps_on() || hm_timeline_on() || hm_touch_lat_on()) ? 1 : 0;
	return on != 0;
}

static void
hm_timeline(double created, double committed, double completed, double gpu)
{
	static unsigned printed;
	static double first;

	if (first == 0) first = hm_now();
	if (!hm_timeline_on() || created - first < 30.0 || printed >= 400) return;
	printed++;
	hm_print("timeline: made %.1f committed %.1f done %.1f gpu %.2f\n", created * 1e3, committed * 1e3, completed * 1e3, gpu * 1e3);
}

static void
hm_completed(hakios_metal_cb *cb, void *context)
{
	HakiosMetalCommandBuffer *self = (HakiosMetalCommandBuffer *)context;

	const BOOL needTime = hm_stamps_on();
	const double now = needTime ? hm_now() : 0.0;

	if (hm_timeline_on()) {
		hm_timeline([self hakiosCreatedAt], [self GPUStartTime], now, (double)hakios_metal_cb_gpu_nanoseconds(cb) / 1e9);
	}
	if (hm_touch_lat_on()) {
		/* (hakios) boot-arg touch_lat=1: "tl: M made US committed US done US gpu US" of every command buffer, in
		 * the microseconds of mach_absolute_time the other "tl:" lines use (the display's tl: v and tl: y beside it) */
		fprintf(stderr, "tl: M made %.0f committed %.0f done %.0f gpu %.0f\n", [self hakiosCreatedAt] * 1e6,
			[self GPUStartTime] * 1e6, now * 1e6, (double)hakios_metal_cb_gpu_nanoseconds(cb) / 1e3);
	}
	if (hm_fps_on()) {
		hm_fps_note(NO, (double)hakios_metal_cb_gpu_nanoseconds(cb) / 1e9, now - [self GPUStartTime], cb);
	}
	if (needTime && hm_spike_on()) [self hakiosSpikeAt:now];
	/* hakios-metal's queue thread has no autorelease pool of its own, and the NSError built here and whatever a
	 * handler autoreleases would otherwise leak, silently, once per command buffer */
	if ([self hakiosDeferCompleted]) return;   /* (async submit: after the scheduled handlers, which let go of the reference) */
	@autoreleasepool {
		[self hakiosCompletedNow];
	}
	[self release];
}

/* boot-arg metal_async_submit=1 (default 0: as before). -commit hands the buffer to the core queue's submitter thread (an in-order FIFO a
 * queue) instead of making the submit ioctl on the committing thread, which is CoreAnimation's render thread: 0.5-1 ms a frame, more when
 * the kernel's GPU lock is contended or its scanout wait (gpu_scanout_wait=2) holds the call. What needs the submission waits for it:
 * -waitUntilScheduled and -waitUntilCompleted wait for the scheduled stage (the kernel knows by then what the buffer draws, so a swap after
 * -waitUntilScheduled is held back for it as it is today), and the scheduled handlers run when it has made the call -- NOT on the
 * submitter's thread (a handler that blocked there, e.g. in -waitUntilCompleted of a later buffer, would wait for the submission it is holding
 * up): the submitter only signals and hands them to a serial queue, in commit order, and the completion handlers of the buffer follow once they
 * have run (hm_completed defers to it). Consequences: -waitUntilScheduled waits for the handlers too (not from inside one, on that queue);
 * -waitUntilCompleted waits for the submission and the GPU, and the completion handlers of a buffer whose scheduled handlers are slow may run just
 * after it returns. The line "async submit: ..." comes from the core every 5 s. */
static BOOL
hm_async_submit(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_async_submit=1") ? 1 : 0;
		if (on) hm_print("metal_async_submit=1 (-commit hands the submission to a submitter thread; -waitUntilScheduled waits for it)\n");   /* (nothing said when off: as before) */
	}
	return on != 0;
}

static dispatch_queue_t hm_sched_queue_;
static const void *hm_sched_key = &hm_sched_queue_;

static dispatch_queue_t
hm_sched_queue(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);

		hm_sched_queue_ = dispatch_queue_create("hakios.metal.scheduled", attr);
		dispatch_queue_set_specific(hm_sched_queue_, hm_sched_key, (void *)hm_sched_key, NULL);
	});
	return hm_sched_queue_;
}

/* (on the submitter's thread: it only signals and hands over; the buffer, retained for this by hakiosCommitToCore, is released here) */
static void
hm_scheduled(hakios_metal_cb *cb, void *context)
{
	HakiosMetalCommandBuffer *self = (HakiosMetalCommandBuffer *)context;

	(void)cb;
	[self hakiosScheduledSubmitted];
	[self release];
}

- (void)hakiosScheduledSubmitted
{
	if (_sent != NULL) dispatch_semaphore_signal(_sent);
	[self retain];
	dispatch_async(hm_sched_queue(), ^{
		BOOL completeNow;

		@autoreleasepool {
			[self hakiosDeliverScheduled];
		}
		@synchronized (self) {
			_schedDelivered = YES;
			completeNow = _completeWaiting;
			_completeWaiting = NO;
		}
		if (_schedSem != NULL) dispatch_semaphore_signal(_schedSem);
		if (completeNow) {   /* the GPU was done first: hm_completed left the completion handlers to run after these */
			@autoreleasepool {
				[self hakiosCompletedNow];
			}
			[self release];   /* (the commit's reference, which hm_completed would have let go) */
		}
		[self release];
	});
}

/* hm_completed: YES when the scheduled handlers have not all run yet (they are queued, or running): the completion handlers are left to
 * run after them, from the scheduled delivery, which then lets go of the commit's reference */
- (BOOL)hakiosDeferCompleted
{
	@synchronized (self) {
		if (_schedLater && !_schedDelivered) {
			_completeWaiting = YES;
			return YES;
		}
	}
	return NO;
}

- (void)hakiosScheduledNow
{
	if (_sent != NULL) dispatch_semaphore_signal(_sent);
	[self hakiosDeliverScheduled];
}

/* The commit itself, on the committing thread or the queue's serial queue (a held one). With async submit the scheduled stage comes later, from
 * hm_scheduled (which holds the buffer until then); otherwise it is over when hakios_metal_cb_commit returns. */
- (BOOL)hakiosCommitToCore
{
	BOOL later = NO;

	if (hm_async_submit() && hakios_metal_queue_async_submit([_queue hakiosQueue])) {
		if (_sent == NULL) _sent = dispatch_semaphore_create(0);
		_schedSem = dispatch_semaphore_create(0);
		[self retain];
		@synchronized (self) {
			later = hakios_metal_cb_on_scheduled(_cb, hm_scheduled, self) != 0;
			_schedLater = later;
		}
		if (!later) [self release];
	}
	hakios_metal_cb_commit(_cb, hm_completed, self);
	return later;   /* NO: the caller makes the scheduled stage now, as it always did (-hakiosScheduledNow) */
}

/* metal_glyphdump: a render encoder of this buffer ended a pass that drew glyph-chain pipelines (PROGS, hm_gd_chain_bits). The first
 * pass of a buffer claims one of the N buffers (the others of the boot are left alone); its attachments are copied after the pass,
 * and the digest is logged when the buffer completes */
- (void)hakiosGlyphPass:(const struct hakios_metal_render_pass *)pass progs:(unsigned)progs
{
	if (_glyphSerial == ~0u || hakios_metal_cb_error(_cb)[0] != '\0') return;
	if (_glyphSerial == 0) {
		/* only a pass past the path stage (accumulator, filters, primitive_image) claims a buffer: plane_color alone (every colour
		 * clear, run 135318) and the path passes (clean in run 142046, five buffers of them spent the budget) do not. An uber pass
		 * (bit 7, only set when it samples a BGR10A2 texture: the glyph's composite) does, as it may be in a buffer of its own */
		if ((progs & 0xf8u) == 0) return;
		unsigned n = atomic_fetch_add(&hm_gd_buffers, 1);

		if (n >= hm_gd_budget()) {
			_glyphSerial = ~0u;
			return;
		}
		_glyphSerial = n + 1;
		_glyphPasses = [[NSMutableArray alloc] init];
		HM_ONCE("metal_glyphdump: the glyph chain's passes are copied out and logged (gdump: lines)\n");
		{
			NSMutableArray *passes = _glyphPasses;
			const unsigned serial = _glyphSerial;

			[self addCompletedHandler:^(id<MTLCommandBuffer> done) {   /* (the block holds PASSES) */
				hm_gd_report(passes, serial);
			}];
		}
	}
	if ([_glyphPasses count] >= HM_GD_PASSES) return;
	{
		HMGlyphPass *gp = hm_gd_snapshot(_cb, [(HakiosMetalDevice *)[(id<MTLCommandBuffer>)self device] hakiosDevice], pass, progs,
						 (unsigned)[_glyphPasses count]);

		[_glyphPasses addObject:gp];
		[gp release];
	}
}

- (void)hakiosTurnAtCommit:(id)texture
{
	if (_turned == nil) _turned = [[NSMutableArray alloc] init];
	if (![_turned containsObject:texture]) [_turned addObject:texture];
}

/* YES the first time this buffer writes into ROOT: its write-back copies the whole surface, so one claim covers them all */
- (BOOL)hakiosClaimShadowRoot:(id)root
{
	if (_shadowRoots == nil) _shadowRoots = [[NSMutableArray alloc] init];
	if ([_shadowRoots containsObject:root]) return NO;
	[_shadowRoots addObject:root];
	return YES;
}

- (void)commit
{
	BOOL met = YES;

	if (_committed) {
		HM_ONCE("a command buffer was committed twice; Metal asserts on that, this plug-in does nothing the second time\n");
		return;
	}
	_committed = YES;
	_committedAt = hm_stamps_on() ? hm_now() : 0.0;
	if (hm_spike_on()) {
		_committedPipeNs = __atomic_load_n(&hm_pipe_ns, __ATOMIC_RELAXED);
		_committedShadows = __atomic_load_n(&hm_shadow_copies, __ATOMIC_RELAXED);
	}
	/* (metal_prewarm: a queue that commits what renders into a window server surface is CoreAnimation's; a flag test per commit) */
	if (_ioTarget && hm_prewarm_mb != 0) hakios_metal_queue_prewarm([_queue hakiosQueue]);
	/* each turned framebuffer drawn into, laid into its surface by the 2D engine after everything that drew it */
	for (HakiosMetalTexture *t in _turned) {
		[t hakiosTurnInto:_cb];
	}
	[self retain];
	for (NSArray *w in _waits) {
		met = met && [[w objectAtIndex:0] hakiosReached:[[w objectAtIndex:1] unsignedLongLongValue]];
	}
	if (hm_fps_on()) {
		hm_fps_encoded(_committedAt - _createdAt, !met || [_queue hakiosDeferring]);
	}
	if (!met || [_queue hakiosDeferring]) {
		/* held: committed to the GPU from the queue's own serial queue once every value it waits for has come */
		NSArray *waits = [_waits copy];

		_sent = dispatch_semaphore_create(0);
		[self retain];
		[_queue hakiosDefer:^{
			for (NSArray *w in waits) {
				const uint64_t v = [[w objectAtIndex:1] unsignedLongLongValue];

				if (!_waitsAfterSignal) {
					[[w objectAtIndex:0] hakiosWaitFor:v];
				} else if (![[w objectAtIndex:0] waitUntilSignaledValue:v timeoutMS:5000]) {
					/* shortcut: a wait for a value this buffer or another queue signals only after it is done is given up after 5 s
					 * and the buffer is failed; splitting the buffer at the event is the full answer */
					hm_print("refused: a command buffer waited 5 s for an event that signals after it, its own signals included; it is failed\n");
					hakios_metal_cb_skip_refused(_cb, 0);   /* (else the refusal only counts, and the buffer runs on) */
					hakios_metal_cb_refuse(_cb, "a wait for an event that did not come within 5 s, after a signal of the same buffer");
					break;
				}
			}
			[waits release];
			if (![self hakiosCommitToCore]) [self hakiosScheduledNow];
			[self release];
		}];
		return;
	}
	{
		const double began = hm_fps_on() ? hm_now() : 0.0;

		const BOOL later = [self hakiosCommitToCore];

		if (began != 0.0) hm_fps_commit(hm_now() - began);
		else if (hm_rt_only_on()) hm_rt_commit(hm_now());   /* (waitstack=rt without metal_fps: the frame boundaries only) */
		if (!later) [self hakiosScheduledNow];   /* (after the timing, as before) */
	}
}

/* abstract in _MTLCommandBuffer (its body is doesNotRecognizeSelector:), so inheriting it aborts. The deadline is
 * for a GPU scheduler to order by; there is one ring here and nothing to tell, but the COMMIT must happen: a late
 * frame is a late frame, a frame never committed is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	HM_ONCE("a command buffer was committed with a deadline; one ring, no scheduler to tell: committed, deadline not promised\n");
	[self commit];
}

- (void)waitUntilScheduled
{
	if (!_committed) {
		HM_ONCE("a command buffer was waited on for scheduling before it was committed; Metal would wait for ever, "
			"this plug-in returns\n");
	}
	/*
	 * Committed straight away: hakios_metal_cb_commit returned with it scheduled, nothing left to wait for. A held commit (an event
	 * it waits for had not come, -commit above) is not in the kernel yet: CoreAnimation waits for scheduling before it swaps, and a
	 * frame swapped before its work reached the GPU was put on the panel at once (the kernel waits only for what it knows) and then
	 * drawn into while shown -- torn pictures and black bands in the app switcher and at an application's launch. Waited for here
	 * (boot-arg metal_sched_wait=0: not, as before), at most 100 ms.
	 */
	static int wait = -1;

	if (wait < 0) {
		wait = hm_boot_arg_set("metal_sched_wait=0") ? 0 : 1;
		hm_print("metal_sched_wait=%d (-waitUntilScheduled waits for a held commit to reach the GPU)\n", wait);
	}
	if ((wait || _schedLater) && _committed && _sent != NULL) {
		static unsigned waits, late;
		const double began = hm_now();

		if (_schedLater) {
			/* async submit: the submission (at most 100 ms), then the scheduled handlers having run (at most 100 ms more), the stage as
			 * it is over today when -commit returns. Not the second from a scheduled handler itself: it would wait for itself. */
			BOOL late_ = NO;

			if (dispatch_semaphore_wait(_sent, DISPATCH_TIME_NOW) != 0) {
				hakios_metal_async_note_wait();
				late_ = dispatch_semaphore_wait(_sent, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0;
			}
			if (!late_) {
				dispatch_semaphore_signal(_sent);
				if (dispatch_get_specific(hm_sched_key) == NULL) {
					if (dispatch_semaphore_wait(_schedSem, DISPATCH_TIME_NOW) != 0) {
						late_ = dispatch_semaphore_wait(_schedSem, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0;
					}
					if (!late_) dispatch_semaphore_signal(_schedSem);
				}
			}
			if (late_) late++;
			return;
		}

		if (dispatch_semaphore_wait(_sent, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) == 0) {
			dispatch_semaphore_signal(_sent);
		} else {
			late++;
		}
		if (waits++ < 8 || late == 1) {
			hm_print("waitUntilScheduled: a held commit waited for %.2f ms (%u so far, %u past 100 ms)\n", (hm_now() - began) * 1000, waits, late);
		}
	}
}

- (void)waitUntilCompleted
{
	if (!_committed) {
		HM_ONCE("a command buffer was waited on before it was committed; Metal would wait for ever, this plug-in returns\n");
		return;
	}
	if (_sent != NULL) {
		/* a held commit: first that it has reached the GPU (passed on to the next waiter) */
		/* (async submit: the submission is certain to be made, so for ever is safe; only the submission is waited for here, not the
		 * scheduled handlers, which a caller on their queue would wait for itself) */
		if (_schedLater && dispatch_semaphore_wait(_sent, DISPATCH_TIME_NOW) == 0) dispatch_semaphore_signal(_sent);
		else if (_schedLater) hakios_metal_async_note_wait();
		dispatch_semaphore_wait(_sent, DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(_sent);
	}
	{
		const double began = hm_fps_on() ? hm_now() : 0.0;

		hakios_metal_cb_wait(_cb);   /* returns after the completion callback has run: the handlers are delivered by then */
		if (began != 0.0) hm_fps_waited(hm_now() - began);
	}
}

/* --- handlers --- */

/* where a handler runs: on the completion queue the daemon named, if it named one, else right here */
- (void)hakiosDeliver:(MTLCommandBufferHandler)handler
{
	dispatch_queue_t queue = [_queue hakiosCompletionQueue];

	if (queue != nil) {
		dispatch_async(queue, ^{ handler((id<MTLCommandBuffer>)self); });   /* the block retains the buffer and the handler */
		return;
	}
	handler((id<MTLCommandBuffer>)self);
}

- (void)hakiosDeliverScheduled
{
	NSArray *scheduled;

	@synchronized (self) {
		scheduled = _scheduled;
		_scheduled = nil;
		_schedDone = YES;
	}
	for (id handler in scheduled) {
		[self hakiosDeliver:(MTLCommandBufferHandler)handler];
	}
	[scheduled release];
}

- (void)hakiosCompletedNow
{
	NSArray *completed;

	[self error];   /* built now, on the completing thread, so that a handler reading -error gets the sentence */
	/* the events this buffer signals, now that its work is done: before its handlers, which may read them */
	for (NSArray *sg in _signals) {
		[[sg objectAtIndex:0] hakiosSignal:[[sg objectAtIndex:1] unsignedLongLongValue]];
	}
	@synchronized (self) {
		completed = _completed;
		_completed = nil;
		_completedTaken = YES;
	}
	for (id handler in completed) {
		[self hakiosDeliver:(MTLCommandBufferHandler)handler];
	}
	[completed release];
	[self hakiosPaySlot];
}

/*
 * boot-arg metal_handlers=1 (a diagnostic): each different handler a process puts on its command buffers, said once --
 * the block's function and the three calls that added it, as unslid addresses of the shared cache (ipsw dyld a2s names
 * them) or IMAGE+OFFSET -- so that what the window server does when a frame's GPU work is scheduled or done can be read.
 * (iOS 27.2's window server: MetalContext::prepare_new_command_buffer's block counts completed buffers,
 * MetalContext::flush's reads GPUStartTime and GPUEndTime, MetalContext::delete_image's is a scheduled one.)
 */
extern const void *_dyld_get_shared_cache_range(size_t *length);

static void
hm_where(char *out, size_t size, uintptr_t address)
{
	size_t length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&length);
	Dl_info info;

	if (address >= cache && address < cache + length) {
		snprintf(out, size, " %lx", (unsigned long)(address - cache + 0x180000000UL));
	} else if (dladdr((const void *)address, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		snprintf(out, size, " %s+%lx", base != NULL ? base + 1 : info.dli_fname, (unsigned long)(address - (uintptr_t)info.dli_fbase));
	} else {
		snprintf(out, size, " ?%lx", (unsigned long)address);
	}
}

static void
hm_note_handler(const char *kind, id handler)
{
	static int on = -1;
	static uintptr_t seen[96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	void *frames[5];
	char line[512];
	size_t at;
	uintptr_t invoke, key;
	int n;

	if (on < 0) {
		on = hm_boot_arg_set("metal_handlers=1");
	}
	if (!on || handler == NULL) {
		return;
	}
	invoke = (uintptr_t)ptrauth_strip(((void **)(__bridge void *)handler)[2], ptrauth_key_function_pointer);
	n = backtrace(frames, 5);
	key = invoke ^ (uintptr_t)kind ^ (n > 2 ? (uintptr_t)frames[2] : 0);
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count; i++) {
		if (seen[i] == key) {
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	if (count < sizeof(seen) / sizeof(seen[0])) {
		seen[count++] = key;
	}
	pthread_mutex_unlock(&lock);
	at = (size_t)snprintf(line, sizeof(line), "handler: %s, its function", kind);
	hm_where(line + at, sizeof(line) - at, invoke);
	at += strlen(line + at);
	at += (size_t)snprintf(line + at, sizeof(line) - at, "; added from");
	for (int i = 2; i < n && at < sizeof(line) - 40; i++) {
		hm_where(line + at, sizeof(line) - at, (uintptr_t)ptrauth_strip(frames[i], ptrauth_key_return_address));
		at += strlen(line + at);
	}
	hm_print("%s\n", line);
}

/* A handler added once the stage it is about has passed is delivered at once rather than dropped: Metal calls that
 * undefined, and losing it would be exactly the kind of silence this file exists to stop having. */
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	hm_note_handler("scheduled", handler);
	@synchronized (self) {
		if (!_committed || (_schedLater && !_schedDone)) {   /* (async submit: not before the submission has been made) */
			if (_scheduled == nil) {
				_scheduled = [[NSMutableArray alloc] init];
			}
			[_scheduled addObject:[[handler copy] autorelease]];
			return;
		}
	}
	[self hakiosDeliver:handler];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	hm_note_handler("completed", handler);
	/* (whether the completion has taken the handlers, and not the status: the status waits for a deferred commit, whose
	 * failure completes the buffer on the recording thread under this lock -- see -error) */
	@synchronized (self) {
		if (!_completedTaken) {
			if (_completed == nil) {
				_completed = [[NSMutableArray alloc] init];
			}
			[_completed addObject:[[handler copy] autorelease]];
			return;
		}
	}
	[self hakiosDeliver:handler];
}

/* --- presenting --- */

/* Metal's definition is a scheduled handler that sends the drawable -present (MTLCommandBuffer.h): its display then
 * waits for the GPU's work on the surface before it shows it. Nothing here waits so: the compositor and the display
 * read the surface as soon as it is presented, and a drawable presented when its buffer was merely scheduled was
 * shown half resolved -- sokol's clear sample, a band of black rows in some frames. So it is presented when the
 * buffer has COMPLETED, which is what Metal's display waits for anyway; the drawable is kept until then */
- (void)presentDrawable:(id)drawable
{
	if (drawable == nil) {
		return;
	}
	if (![drawable respondsToSelector:@selector(present)]) {
		hm_print("refused: -presentDrawable: of a %s, which does not answer -present; nothing is presented\n", class_getName(object_getClass(drawable)));
		return;
	}
	[drawable retain];
	[self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
		(void)cb;
		[drawable present];
		[drawable release];
		hm_fps_note(YES, 0, 0, NULL);
	}];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)time
{
	(void)time;
	[self presentDrawable:drawable];
}

- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration
{
	(void)duration;
	[self presentDrawable:drawable];
}

/* MTLEvent orders work across command buffers and queues (HakiosMetalEvent): a signal is applied when this buffer
 * completes, a wait holds the buffer back from the GPU until the value has come. An event of another kind -- another
 * device's, another process's handle -- has no value here to wait for, and fails the buffer by name. */
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		hm_print("refused: a signal of a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		hakios_metal_cb_refuse(_cb, "a signal of an event that is not this device's");
		return;
	}
	if (_signals == nil) _signals = [[NSMutableArray alloc] init];
	[_signals addObject:@[ event, @(value) ]];
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		hm_print("refused: a wait for a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		hakios_metal_cb_refuse(_cb, "a wait for an event that is not this device's");
		return;
	}
	for (NSArray *sg in _signals) {   /* met by an earlier signal of this buffer, which comes first in order */
		if ([sg objectAtIndex:0] == event && [[sg objectAtIndex:1] unsignedLongLongValue] >= value) return;
	}
	if ([_signals count] != 0) _waitsAfterSignal = YES;
	if (_waits == nil) _waits = [[NSMutableArray alloc] init];
	[_waits addObject:@[ event, @(value) ]];
	if (_cb != NULL) hakios_metal_cb_set_overlap(_cb, 0);   /* (metal_overlap: what waits for an event goes whole, at the commit) */
}

/* Sent by the window server to every command buffer it makes (78 unrecognized-selector aborts in one boot): declared on
 * IOGPUMetalCommandBuffer, a class and not a protocol. Protected content is memory the GPU reads and the processor
 * cannot, which this port has none of, so the value is kept and not honoured -- the window server asks for it on
 * buffers that carry no protected content at all. */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		HM_ONCE("a command buffer was asked for protection options %lu; there is no protected memory here, so the "
			"request is kept and not honoured\n", (unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions { return _protectionOptions; }

/* iOS 26 and 27: CA::OGL::MetalContext::start_command_buffer names the tasks a command buffer's GPU time is billed to
 * (memory and energy accounting, Apple's GPU driver), on every command buffer of the window server; declared by no
 * protocol, so the forwarder raised and backboardd ended at its first frame (iOS 27.2: 5 times in 180 s). There is no
 * such accounting here: the tasks are not kept. */
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count
{
	(void)ids;
	HM_ONCE("command buffers name %lu responsible task(s) for their GPU time; there is no accounting of it here\n",
		(unsigned long)count);
}

@end

/* ============================================================================================================
 * The blit encoder: copy and fill, by the GPU's command processor
 * ============================================================================================================ */

@implementation HakiosMetalBlitCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLBlitCommandEncoder), "MTLBlitCommandEncoder");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

/* a buffer of another device, or an object standing in for one, cannot be bound here; said by name */
static hakios_metal_buffer *
hm_buffer_of(id self, id object, const char *what)
{
	if (object == nil) {
		hm_print("refused: a blit on %s without a %s buffer\n", class_getName(object_getClass(self)), what);
		return NULL;
	}
	if (![object isKindOfClass:[HakiosMetalBuffer class]]) {
		hm_print("refused: the %s buffer is a %s, not a buffer of this device\n", what, class_getName(object_getClass(object)));
		return NULL;
	}
	return [(HakiosMetalBuffer *)object hakiosBuffer];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
	hakios_metal_buffer *from = hm_buffer_of(self, source, "source");
	hakios_metal_buffer *to = hm_buffer_of(self, destination, "destination");
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];

	if (from == NULL || to == NULL) {
		hakios_metal_cb_refuse(cb, "a buffer copy named a buffer that is not this device's");
		return;
	}
	if (hakios_metal_cb_copy(cb, from, sourceOffset, to, destinationOffset, size) != 0) {
		hm_print("refused: a copy of %lu bytes: %s\n", (unsigned long)size, hakios_metal_error());   /* the buffer ends in error */
	}
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	hakios_metal_buffer *target = hm_buffer_of(self, buffer, "fill");
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];

	if (target == NULL) {
		hakios_metal_cb_refuse(cb, "a fill named a buffer that is not this device's");
		return;
	}
	if (hakios_metal_cb_fill(cb, target, range.location, range.length, value) != 0) {
		hm_print("refused: a fill of %lu bytes: %s\n", (unsigned long)range.length, hakios_metal_error());
	}
}

/* Correct as nothing, and a statement about this device rather than a shortcut: a fence orders passes within a queue,
 * and this queue runs every command buffer, and every command in it, in order -- hakios-metal invalidates the GPU's
 * caches before a dispatch and flushes them after it, so what a blit wrote is what the next dispatch reads. */
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }

/* a texture of this device, or a refusal by name (the command buffer ends in error); a shadow's copy is refreshed first, and
 * when WRITTEN it is claimed for the write-back, as a draw's is */
static hakios_metal_texture *
hm_blit_texture(HakiosMetalCommandBuffer *buffer, id object, const char *what, BOOL written)
{
	if (object == nil || ![object isKindOfClass:[HakiosMetalTexture class]]) {
		char why[160];

		snprintf(why, sizeof(why), "a texture copy's %s is %s, not a texture of this device", what,
			 object != nil ? class_getName(object_getClass(object)) : "nil");
		hm_print("refused: %s\n", why);
		hakios_metal_cb_refuse([buffer hakiosCommandBuffer], why);
		return NULL;
	}
	HakiosMetalTexture *texture = (HakiosMetalTexture *)object;

	if ([texture hakiosIsShadow]) {
		[texture hakiosRefreshShadow];
		if (written) {
			[texture hakiosKernelWritesShadow];
			hm_shadow_written(texture, buffer);
		}
	}
	return [texture hakiosTexture];
}

/* Texture copies are hakios-metal's 2D engine (hakios_metal_cb_blit: turnip's r2d copy, one pixel format, texel for
 * texel). One slice is what a texture here has; a region with depth other than 1 is refused by name. */
- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];
	hakios_metal_texture *from = hm_blit_texture(_commandBuffer, sourceTexture, "source", NO);
	hakios_metal_texture *to = from != NULL ? hm_blit_texture(_commandBuffer, destinationTexture, "destination", YES) : NULL;

	if (to == NULL) {
		return;
	}
	if (sourceSlice != 0 || destinationSlice != 0 || sourceOrigin.z != 0 || destinationOrigin.z != 0 || sourceSize.depth != 1) {
		char why[160];

		snprintf(why, sizeof(why), "a texture copy of slice %lu into slice %lu, depth %lu at z %lu: one slice and depth 1 are served",
			 (unsigned long)sourceSlice, (unsigned long)destinationSlice, (unsigned long)sourceSize.depth, (unsigned long)sourceOrigin.z);
		hm_print("refused: %s\n", why);
		hakios_metal_cb_refuse(cb, why);
		return;
	}
	if (hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y, (unsigned)sourceSize.width,
				 (unsigned)sourceSize.height, to, (unsigned)destinationLevel, (unsigned)destinationOrigin.x,
				 (unsigned)destinationOrigin.y, (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0) {
		/* the buffer ends in error; what was asked, for telling a copy of a texture onto itself from two textures that
		 * share their memory */
		hm_print("refused: a texture copy: %s (%s texture %p, level %lu, %lux%lu at (%lu, %lu), into %p level %lu at (%lu, %lu))\n",
			 hakios_metal_error(), sourceTexture == destinationTexture ? "one" : "two", (void *)sourceTexture,
			 (unsigned long)sourceLevel, (unsigned long)sourceSize.width, (unsigned long)sourceSize.height,
			 (unsigned long)sourceOrigin.x, (unsigned long)sourceOrigin.y, (void *)destinationTexture,
			 (unsigned long)destinationLevel, (unsigned long)destinationOrigin.x, (unsigned long)destinationOrigin.y);
	}
}

/* levelCount levels from sourceLevel, each whole, into the same levels from destinationLevel */
- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id)destinationTexture destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount
{
	if (sliceCount != 1) {
		hakios_metal_cb_refuse([_commandBuffer hakiosCommandBuffer], "a texture copy of several slices: one slice is served");
		hm_print("refused: a texture copy of %lu slices: one slice is served\n", (unsigned long)sliceCount);
		return;
	}
	for (NSUInteger l = 0; l < levelCount; l++) {
		NSUInteger w = [sourceTexture width] >> (sourceLevel + l), h = [sourceTexture height] >> (sourceLevel + l);

		[self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel + l sourceOrigin:MTLOriginMake(0, 0, 0)
			   sourceSize:MTLSizeMake(w ? w : 1, h ? h : 1, 1) toTexture:destinationTexture destinationSlice:destinationSlice
		     destinationLevel:destinationLevel + l destinationOrigin:MTLOriginMake(0, 0, 0)];
	}
}

/* every level, each whole: the two textures of one size and level count (Metal's own rule for this form) */
- (void)copyFromTexture:(id)sourceTexture toTexture:(id)destinationTexture
{
	NSUInteger levels = MIN([sourceTexture mipmapLevelCount], [destinationTexture mipmapLevelCount]);

	[self copyFromTexture:sourceTexture sourceSlice:0 sourceLevel:0 toTexture:destinationTexture destinationSlice:0 destinationLevel:0
		   sliceCount:1 levelCount:levels];
}

/* each level from the one above, halved with linear filtering (hakios_metal_cb_generate_mipmaps) */
- (void)generateMipmapsForTexture:(id)texture
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];
	hakios_metal_texture *t = hm_blit_texture(_commandBuffer, texture, "texture", YES);

	if (t != NULL && hakios_metal_cb_generate_mipmaps(cb, t) != 0) {
		hm_print("refused: generateMipmaps of a %lux%lu texture of %lu levels: %s\n", (unsigned long)[texture width],
			 (unsigned long)[texture height], (unsigned long)[texture mipmapLevelCount], hakios_metal_error());
	}
}

/* Buffer-texture copies go through the 2D engine too: the buffer's rows are a texture of the other side's format over the
 * same memory (hakios_metal_texture_new_buffer), and that texture is blitted. The GPU takes such rows only at a pitch and
 * a start that are multiples of 64 bytes; rows that are not are first copied, one GPU copy per row in the same command
 * buffer, through a staging buffer laid out that way -- sokol-gfx uploads a 320-byte-wide picture from wherever its
 * staging ring puts it. The command buffer keeps every buffer and texture it names, so the handles go at once. */
static hakios_metal_texture *
hm_rows_texture(HakiosMetalBlitCommandEncoder *self, hakios_metal_cb *cb, hakios_metal_buffer *buffer, uint64_t offset,
		uint64_t bytesPerRow, hakios_metal_texture *like, MTLSize size, hakios_metal_buffer **staging, uint64_t *stagedPitch)
{
	hakios_metal_texture *rows;

	*staging = NULL;
	*stagedPitch = bytesPerRow;
	if (offset % 64 != 0 || bytesPerRow % 64 != 0) {
		*stagedPitch = (bytesPerRow + 63) & ~(uint64_t)63;
		*staging = hakios_metal_buffer_new([(HakiosMetalDevice *)[self device] hakiosDevice], *stagedPitch * size.height);
		if (*staging == NULL) {
			return NULL;
		}
		offset = 0;
	}
	rows = hakios_metal_texture_new_buffer(*staging != NULL ? *staging : buffer, MTLTextureType2D, hakios_metal_texture_format(like),
					       (unsigned)size.width, (unsigned)size.height, 1 | 2 | 4, offset, *stagedPitch);
	(void)cb;
	return rows;
}

/* the same copy with blit options: MTLBlitOptionNone is the copy above; the others (a depth or stencil plane of a
 * combined format, PVRTC rows) are layouts this device does not have, refused by name */
- (void)copyFromBuffer:(id)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin options:(MTLBlitOption)options
{
	if (options != MTLBlitOptionNone) {
		char why[120];

		snprintf(why, sizeof(why), "a buffer-to-texture copy with blit options %#lx: only MTLBlitOptionNone is served", (unsigned long)options);
		hm_print("refused: %s\n", why);
		hakios_metal_cb_refuse([_commandBuffer hakiosCommandBuffer], why);
		return;
	}
	[self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
		  sourceSize:sourceSize toTexture:destinationTexture destinationSlice:destinationSlice destinationLevel:destinationLevel
	   destinationOrigin:destinationOrigin];
}

- (void)copyFromBuffer:(id)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];
	hakios_metal_buffer *from = hm_buffer_of(self, sourceBuffer, "source");
	hakios_metal_texture *to = from != NULL ? hm_blit_texture(_commandBuffer, destinationTexture, "destination", YES) : NULL;
	hakios_metal_buffer *staging;
	hakios_metal_texture *rows;
	uint64_t pitch;
	int failed = 0;

	(void)sourceBytesPerImage;   /* one image: depth 1 is all a texture here has */
	if (from == NULL) {
		hakios_metal_cb_refuse(cb, "a buffer-to-texture copy named a buffer that is not this device's");
		return;
	}
	if (to == NULL) {
		return;
	}
	/* a layer of an array or cube, or planes of a 3D texture: the processor copies them out of the buffer's shared memory
	 * when the copy is encoded, as for block formats below -- the 2D copy writes one 2D image, and Resident Evil 4 fills
	 * its 64-layer and 3D tables so */
	if ((destinationSlice != 0 || destinationOrigin.z != 0 || sourceSize.depth != 1 ||
	     hm_layered(hakios_metal_texture_type(to)) || hakios_metal_texture_type(to) == MTLTextureType3D) &&
	    sourceSize.width != 0 && sourceSize.height != 0 && sourceSize.depth != 0) {
		const uint8_t *base = hakios_metal_buffer_contents(from);
		const BOOL planes = hakios_metal_texture_type(to) == MTLTextureType3D;

		/* (the offset and the strides are the caller's: what the copy reads is checked against the buffer before it is read) */
		if (base == NULL || (!planes && sourceSize.depth != 1) ||
		    hakios_metal_buffer_holds_region(from, sourceOffset, to, (unsigned)sourceSize.width, (unsigned)sourceSize.height,
						     (unsigned)sourceSize.depth, sourceBytesPerRow, sourceBytesPerImage) != 0 ||
		    hakios_metal_texture_replace_3d(to, (unsigned)destinationLevel, (unsigned)destinationOrigin.x, (unsigned)destinationOrigin.y,
						    (unsigned)(planes ? destinationOrigin.z : destinationSlice), (unsigned)sourceSize.width,
						    (unsigned)sourceSize.height, (unsigned)sourceSize.depth, base + sourceOffset, sourceBytesPerRow,
						    sourceBytesPerImage) != 0) {
			char why[200];

			snprintf(why, sizeof(why), "a buffer-to-texture copy of %lux%lux%lu into slice %lu at z %lu: %s", (unsigned long)sourceSize.width,
				 (unsigned long)sourceSize.height, (unsigned long)sourceSize.depth, (unsigned long)destinationSlice,
				 (unsigned long)destinationOrigin.z, base == NULL ? "the buffer is mapped nowhere" :
				 (!planes && sourceSize.depth != 1) ? "several slices in one copy are not served" : hakios_metal_error());
			hm_print("refused: %s\n", why);
			hakios_metal_cb_refuse(cb, why);
		}
		return;
	}
	if (sourceSize.width == 0 || sourceSize.height == 0) {
		char why[160];

		snprintf(why, sizeof(why), "a buffer-to-texture copy of %lux%lux%lu into slice %lu at z %lu: one slice, depth 1 and a size are served",
			 (unsigned long)sourceSize.width, (unsigned long)sourceSize.height, (unsigned long)sourceSize.depth,
			 (unsigned long)destinationSlice, (unsigned long)destinationOrigin.z);
		hm_print("refused: %s\n", why);
		hakios_metal_cb_refuse(cb, why);
		return;
	}
	/* A block-compressed format (BC 130-143, PVRTC 160-167, ETC2/EAC 170-183, ASTC 186-236): the 2D engine copies texels,
	 * and a buffer's rows of blocks are no texture it can read, so the blocks are copied by the processor out of the
	 * buffer's memory, which it shares with the GPU -- PVRTC decoded to the RGBA8 its texture holds -- when the copy is
	 * encoded, not when it runs: what an engine wrote into its staging buffer before encoding the upload, as engines do.
	 * Resident Evil 4 loads its ASTC and ETC2 textures so, and drew its missing-texture magenta while these were refused. */
	{
		const unsigned format = hakios_metal_texture_format(to);

		if (format >= 130 && format <= 236) {
			const uint8_t *base = hakios_metal_buffer_contents(from);

			if (base == NULL || hakios_metal_buffer_holds_region(from, sourceOffset, to, (unsigned)sourceSize.width,
									     (unsigned)sourceSize.height, 0, sourceBytesPerRow, 0) != 0 ||
			    hakios_metal_texture_replace_level(to, (unsigned)destinationLevel, (unsigned)destinationOrigin.x,
									       (unsigned)destinationOrigin.y, (unsigned)sourceSize.width,
									       (unsigned)sourceSize.height, base + sourceOffset, sourceBytesPerRow) != 0) {
				hm_print("refused: a buffer-to-texture copy of %lux%lu at (%lu, %lu) into block format %u: %s\n", (unsigned long)sourceSize.width,
					 (unsigned long)sourceSize.height, (unsigned long)destinationOrigin.x, (unsigned long)destinationOrigin.y, format,
					 base == NULL ? "the buffer is mapped nowhere" : hakios_metal_error());
				hakios_metal_cb_refuse(cb, "a buffer-to-texture copy into a block-compressed texture");
			}
			return;
		}
	}
	rows = hm_rows_texture(self, cb, from, sourceOffset, sourceBytesPerRow, to, sourceSize, &staging, &pitch);
	if (rows == NULL) {
		hm_print("refused: a buffer-to-texture copy of %lux%lu from offset %lu, %lu bytes a row: %s\n", (unsigned long)sourceSize.width,
			 (unsigned long)sourceSize.height, (unsigned long)sourceOffset, (unsigned long)sourceBytesPerRow, hakios_metal_error());
		hakios_metal_cb_refuse(cb, "a buffer-to-texture copy's rows could not be made a texture");
		if (staging != NULL) {
			hakios_metal_buffer_free(staging);
		}
		return;
	}
	if (staging != NULL) {
		uint64_t length = hakios_metal_buffer_length(from);

		for (NSUInteger y = 0; y < sourceSize.height && !failed; y++) {
			uint64_t at = sourceOffset + (uint64_t)y * sourceBytesPerRow;
			uint64_t n = at < length ? MIN((uint64_t)sourceBytesPerRow, length - at) : 0;   /* the last row may end early */

			failed = hakios_metal_cb_copy(cb, from, at, staging, (uint64_t)y * pitch, n) != 0;
		}
	}
	if (!failed) {
		failed = hakios_metal_cb_blit(cb, rows, 0, 0, 0, (unsigned)sourceSize.width, (unsigned)sourceSize.height, to,
					      (unsigned)destinationLevel, (unsigned)destinationOrigin.x, (unsigned)destinationOrigin.y,
					      (unsigned)sourceSize.width, (unsigned)sourceSize.height, 0) != 0;
	}
	if (failed) {
		hm_print("refused: a buffer-to-texture copy of %lux%lu: %s\n", (unsigned long)sourceSize.width,
			 (unsigned long)sourceSize.height, hakios_metal_error());   /* the buffer ends in error */
	}
	hakios_metal_texture_free(rows);
	if (staging != NULL) {
		hakios_metal_buffer_free(staging);
	}
}

- (void)copyFromTexture:(id)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
    destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];
	hakios_metal_texture *from = hm_blit_texture(_commandBuffer, sourceTexture, "source", NO);
	hakios_metal_buffer *to = from != NULL ? hm_buffer_of(self, destinationBuffer, "destination") : NULL;
	hakios_metal_buffer *staging;
	hakios_metal_texture *rows;
	uint64_t pitch;
	int failed;

	(void)destinationBytesPerImage;
	if (from == NULL) {
		return;
	}
	if (to == NULL) {
		hakios_metal_cb_refuse(cb, "a texture-to-buffer copy named a buffer that is not this device's");
		return;
	}
	if (sourceSlice != 0 || sourceOrigin.z != 0 || sourceSize.depth != 1 || sourceSize.width == 0 || sourceSize.height == 0) {
		char why[160];

		snprintf(why, sizeof(why), "a texture-to-buffer copy of %lux%lux%lu from slice %lu at z %lu: one slice, depth 1 and a size are served",
			 (unsigned long)sourceSize.width, (unsigned long)sourceSize.height, (unsigned long)sourceSize.depth,
			 (unsigned long)sourceSlice, (unsigned long)sourceOrigin.z);
		hm_print("refused: %s\n", why);
		hakios_metal_cb_refuse(cb, why);
		return;
	}
	rows = hm_rows_texture(self, cb, to, destinationOffset, destinationBytesPerRow, from, sourceSize, &staging, &pitch);
	if (rows == NULL) {
		hm_print("refused: a texture-to-buffer copy of %lux%lu to offset %lu, %lu bytes a row: %s\n", (unsigned long)sourceSize.width,
			 (unsigned long)sourceSize.height, (unsigned long)destinationOffset, (unsigned long)destinationBytesPerRow, hakios_metal_error());
		hakios_metal_cb_refuse(cb, "a texture-to-buffer copy's rows could not be made a texture");
		if (staging != NULL) {
			hakios_metal_buffer_free(staging);
		}
		return;
	}
	failed = hakios_metal_cb_blit(cb, from, (unsigned)sourceLevel, (unsigned)sourceOrigin.x, (unsigned)sourceOrigin.y,
				      (unsigned)sourceSize.width, (unsigned)sourceSize.height, rows, 0, 0, 0, (unsigned)sourceSize.width,
				      (unsigned)sourceSize.height, 0) != 0;
	if (staging != NULL) {
		uint64_t length = hakios_metal_buffer_length(to);

		/* only the row's own bytes: what lies between rows in the destination is the caller's and is not written */
		uint64_t rowBytes = (uint64_t)hakios_metal_texture_bytes_per_pixel(from) * sourceSize.width;

		for (NSUInteger y = 0; y < sourceSize.height && !failed; y++) {
			uint64_t at = destinationOffset + (uint64_t)y * destinationBytesPerRow;
			uint64_t n = at < length ? MIN(MIN(rowBytes, (uint64_t)destinationBytesPerRow), length - at) : 0;

			failed = hakios_metal_cb_copy(cb, staging, (uint64_t)y * pitch, to, at, n) != 0;
		}
	}
	if (failed) {
		hm_print("refused: a texture-to-buffer copy of %lux%lu: %s\n", (unsigned long)sourceSize.width,
			 (unsigned long)sourceSize.height, hakios_metal_error());
	}
	hakios_metal_texture_free(rows);
	if (staging != NULL) {
		hakios_metal_buffer_free(staging);
	}
}

/* indirect command buffers: every one of those selectors is declared by <MTLBlitCommandEncoder>, so each is refused
 * through -forwardInvocation: with its name and its caller */

/* the base class retains the command buffer in its initialiser and releases it only here; its -dealloc aborts on an
 * encoder released without this */
- (void)endEncoding
{
	[super endEncoding];
}

@end

/* ============================================================================================================
 * The compute encoder: bindings and dispatches, each dispatch recorded into hakios-metal's command buffer
 * ============================================================================================================ */

@implementation HakiosMetalComputeCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLComputeCommandEncoder), "MTLComputeCommandEncoder");
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *s = [super methodSignatureForSelector:sel];

	return s != nil ? s : hm_signature([self class], sel);
}

/* A refused binding (a function table, a stage-in region, an acceleration structure ...) is remembered, and the next
 * dispatch is FAILED by it: a kernel run without one of its inputs computes something, and that something would look
 * like a result. Textures and samplers no longer come this way: they have methods below. */
- (void)forwardInvocation:(NSInvocation *)invocation
{
	hm_forward(self, invocation);
	if (_refused[0] == '\0') {
		snprintf(_refused, sizeof(_refused), "-%s was refused on this encoder", sel_getName([invocation selector]));
	}
}

- (void)doesNotRecognizeSelector:(SEL)sel
{
	hm_refusal(self, sel, "is declared by no protocol in this process and implemented by nothing in its class chain; it raises");
	[super doesNotRecognizeSelector:sel];
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (void)dealloc
{
	[_pipeline release];
	for (unsigned i = 0; i < HM_MAX_BUFFERS; i++) {
		[_buffers[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_TEXTURES; i++) {
		[_textures[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_SAMPLERS; i++) {
		[_samplers[i] release];
	}
	[_scratch release];
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }

- (void)setComputePipelineState:(id)state
{
	if (state != nil && ![state isKindOfClass:[HakiosMetalComputePipelineState class]]) {
		hm_print("refused: a pipeline state of class %s is not this device's\n", class_getName(object_getClass(state)));
		snprintf(_refused, sizeof(_refused), "the pipeline state is not this device's");
		return;
	}
	[state retain];
	[_pipeline release];
	_pipeline = state;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_BUFFERS) {
		hm_print("refused: buffer index %lu is past Metal's table of %d\n", (unsigned long)index, HM_MAX_BUFFERS);
		snprintf(_refused, sizeof(_refused), "a buffer index past %d", HM_MAX_BUFFERS);
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		hm_print("refused: the buffer at index %lu is a %s, not a buffer of this device\n", (unsigned long)index,
			 class_getName(object_getClass(buffer)));
		snprintf(_refused, sizeof(_refused), "the buffer at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[buffer retain];
	[_buffers[index] release];
	_buffers[index] = buffer;
	_offsets[index] = offset;
	if (buffer != nil && index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

/* Metal's rule: this moves a buffer already bound at the index, so with nothing bound there is nothing to move */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _buffers[index] != nil) {
		_offsets[index] = offset;
	}
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* Metal's shorthand for small constant data: a buffer here, because that is what the kernel's binding is: a piece of the
 * command buffer's arena (hm_arena_*), or for more than an arena holds a buffer of its own, the encoder's until
 * -endEncoding; hakios-metal keeps either alive past that until the GPU is done with it. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger at = 0;
	HakiosMetalBuffer *arena = [_commandBuffer hakiosArenaBytes:bytes length:length offset:&at];

	if (arena != nil) {
		[self setBuffer:arena offset:at atIndex:index];
		return;
	}
	HakiosMetalBuffer *buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer == nil) {
		snprintf(_refused, sizeof(_refused), "no scratch buffer for %lu bytes at index %lu", (unsigned long)length, (unsigned long)index);
		return;
	}
	if (_scratch == nil) {
		_scratch = [[NSMutableArray alloc] init];
	}
	[_scratch addObject:buffer];
	[self setBuffer:buffer offset:0 atIndex:index];
	[buffer release];
}

/*
 * Textures and samplers, stored BY INDEX and nothing more: Metal allows -setTexture: before -setComputePipelineState:, so
 * the kernel cannot be consulted here, and it is the dispatch (hakios_metal_cb_dispatch2, from the kernel's own declaration
 * of each index as a sampled texture or a written image) that routes a Metal texture index to a TEX_CONST slot or an IBO
 * slot, matches the texture's format against the kernel's element class and refuses by name what does not fit. The class
 * check is the one -setBuffer: makes: an object of another device, or one standing in for a texture, fails the dispatch.
 * Bound objects are retained until the encoder goes, as the buffers are; the dispatch keeps its own references past that.
 */
- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_TEXTURES) {
		hm_print("refused: texture index %lu is past Metal's table of %d\n", (unsigned long)index, HM_MAX_TEXTURES);
		snprintf(_refused, sizeof(_refused), "a texture index past %d", HM_MAX_TEXTURES);
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[HakiosMetalTexture class]]) {
		hm_print("refused: the texture at index %lu is a %s, not a texture of this device\n", (unsigned long)index,
			 class_getName(object_getClass(texture)));
		snprintf(_refused, sizeof(_refused), "the texture at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[texture retain];
	[_textures[index] release];
	_textures[index] = texture;
	/* a surface read through a copy: the copy as the surface is now (what a kernel writes back into the surface is
	 * arranged by the dispatch, for the copies its kernel stores into: -hakiosDispatch:...) */
	[(HakiosMetalTexture *)texture hakiosRefreshShadow];
	if (texture != nil && index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= HM_MAX_SAMPLERS) {
		hm_print("refused: sampler index %lu is past Metal's table of %d\n", (unsigned long)index, HM_MAX_SAMPLERS);
		snprintf(_refused, sizeof(_refused), "a sampler index past %d", HM_MAX_SAMPLERS);
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[HakiosMetalSamplerState class]]) {
		hm_print("refused: the sampler at index %lu is a %s, not a sampler state of this device\n", (unsigned long)index,
			 class_getName(object_getClass(sampler)));
		snprintf(_refused, sizeof(_refused), "the sampler at index %lu is not this device's", (unsigned long)index);
		return;
	}
	[sampler retain];
	[_samplers[index] release];
	_samplers[index] = sampler;
	if (sampler != nil && index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* The LOD clamps narrow a sampler's range per binding; on this GPU they are TEX_SAMP_1's MIN_LOD/MAX_LOD (Mesa
 * fd6_texture.cc:285-286), which hakios-metal computes once per sampler state and the C interface takes no per-binding
 * variant of yet. So the sampler is bound as made, and the clamps are applied only when they ask for nothing the default
 * does not already give: a minimum of 0 and a maximum at or beyond 1000 (Metal's FLT_MAX default, far past any level a
 * one-level texture has). Anything narrower is said once, not silently dropped. */
- (void)setSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	if (!(lodMinClamp == 0.0f && lodMaxClamp >= 1000.0f)) {
		HM_ONCE("a sampler was bound with LOD clamps %g..%g at index %lu; this plug-in binds the sampler as it was made and "
			"does NOT apply per-binding clamps yet (the textures here have one level, which the clamps could only hide)\n",
			(double)lodMinClamp, (double)lodMaxClamp, (unsigned long)index);
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMinClamps[i] lodMaxClamp:lodMaxClamps[i] atIndex:range.location + i];
	}
}

/*
 * Threadgroup memory a kernel declares without a size, for the encoder to supply ([[threadgroup(n)]] with no bound).
 * Index 0 is the argument the front end places past the kernel's static arrays, and each dispatch that follows is
 * given that much past them (hakios_metal_cb_set_threadgroup_length). A second index would start where the first one's
 * length ends, a layout the front end does not make, so a real length there fails the encoder's dispatches rather than
 * have the kernel read memory nobody gave it. (The compositor sends this for its display-dimming kernel.)
 */
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (index == 0) {
		_threadgroupLength = length;
		return;
	}
	if (length != 0) {
		hm_print("refused: %lu bytes of threadgroup memory at index %lu: one threadgroup argument (index 0) is served; "
			 "this encoder's dispatches are failed\n", (unsigned long)length, (unsigned long)index);
		snprintf(_refused, sizeof(_refused), "%lu bytes of dynamic threadgroup memory at index %lu cannot be given",
			 (unsigned long)length, (unsigned long)index);
	}
}

/* An explicit-imageblock kernel's block is the encoder's W x H tile of elements, independent of the threadgroup (CoreAnimation
 * sets 16x32 for a group of 16x16 and 32x32 for 20x20): each thread writes the element at its own position and the kernel
 * copies a slice back out. It is handed to the core at every dispatch (hakios_metal_cb_set_imageblock), which sizes the
 * threadgroup memory as base + W * H * bytes, tells the shader W and H, and refuses by name a block smaller than the
 * group in either dimension. Never set, the block is the group's own size. */
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	_imageblockWidth = width;
	_imageblockHeight = height;
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)threads
{
	[self hakiosDispatch:groups indirect:nil offset:0 threads:threads];
}

/* both dispatches: GROUPS, or (ARGS not nil) the counts three words at OFFSET of ARGS, read by the GPU as it runs */
- (void)hakiosDispatch:(MTLSize)groups indirect:(id)args offset:(NSUInteger)offset threads:(MTLSize)threads
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];
	hakios_metal_buffer *buffers[HM_MAX_BUFFERS];
	uint64_t offsets[HM_MAX_BUFFERS];
	hakios_metal_texture *textures[HM_MAX_TEXTURES];
	hakios_metal_sampler *samplers[HM_MAX_SAMPLERS];
	const unsigned g[3] = { (unsigned)groups.width, (unsigned)groups.height, (unsigned)groups.depth };
	const unsigned t[3] = { (unsigned)threads.width, (unsigned)threads.height, (unsigned)threads.depth };

	if (_pipeline == nil) {
		hm_print("refused: a dispatch with no pipeline state; the command buffer is failed\n");
		hakios_metal_cb_refuse(cb, "a dispatch with no pipeline state");
		return;
	}
	if (_refused[0] != '\0') {
		hm_print("refused: this dispatch, because %s; the command buffer is failed\n", _refused);
		hakios_metal_cb_refuse(cb, _refused);
		return;
	}
	if (hm_kernel_skipped(hakios_metal_kernel_name([_pipeline hakiosKernel]))) {
		return;   /* skipped by the kernel list: nothing encoded (said once by hm_kernel_skipped) */
	}
	for (unsigned i = 0; i < _highest; i++) {
		buffers[i] = _buffers[i] != nil ? [_buffers[i] hakiosBuffer] : NULL;
		offsets[i] = _offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		textures[i] = _textures[i] != nil ? [_textures[i] hakiosTexture] : NULL;
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		samplers[i] = _samplers[i] != nil ? [_samplers[i] hakiosSampler] : NULL;
	}
	/* hakios-metal judges the bindings against the kernel's own declaration (a missing buffer, texture or sampler, an
	 * offset that is not a multiple of 4, a size the metadata contradicts, a texture whose format is not the kernel's
	 * element class or that was made without write usage where the kernel writes) and refuses by name; the command
	 * buffer then ends in error with that sentence, and it is printed here as well. The arrays go up to their
	 * watermarks: an entry past what the kernel declares is ignored there, as Metal ignores it. */
	hakios_metal_cb_set_threadgroup_length(cb, (unsigned)_threadgroupLength);
	hakios_metal_cb_set_imageblock(cb, (unsigned)_imageblockWidth, (unsigned)_imageblockHeight);
	/* a copy of a surface's rows (-hakiosShadow:) the kernel stores into goes back into the surface when the command buffer
	 * completes: the kernel's own declaration says which textures it writes, not the usage the client gave them (a copy only
	 * read has no handler, and no diff of the whole surface on the CPU) */
	for (unsigned i = 0; i < _highestTexture; i++) {
		if (_textures[i] == nil || ![_textures[i] hakiosIsShadow] || hakios_metal_kernel_texture_written([_pipeline hakiosKernel], i) == 0) {
			continue;
		}
		HakiosMetalTexture *written = _textures[i];

		[written hakiosKernelWritesShadow];
		hm_shadow_written(written, _commandBuffer);
	}
	if (args != nil && ![args respondsToSelector:@selector(hakiosBuffer)]) {
		hm_print("refused: an indirect dispatch whose argument buffer is not this device's; the command buffer is failed\n");
		hakios_metal_cb_refuse(cb, "an indirect dispatch's argument buffer from another device");
		return;
	}
	if (args != nil ? hakios_metal_cb_dispatch_indirect(cb, [_pipeline hakiosKernel], [(HakiosMetalBuffer *)args hakiosBuffer], (uint64_t)offset, t,
							    buffers, offsets, _highest, textures, _highestTexture, samplers, _highestSampler) != 0
			: hakios_metal_cb_dispatch2(cb, [_pipeline hakiosKernel], g, t, buffers, offsets, _highest, textures, _highestTexture,
						    samplers, _highestSampler) != 0) {
		hm_print("refused: a dispatch of %s over %ux%ux%u groups of %ux%ux%u with %u buffer, %u texture and %u sampler slots: %s\n",
			 hakios_metal_kernel_name([_pipeline hakiosKernel]), g[0], g[1], g[2], t[0], t[1], t[2], _highest, _highestTexture,
			 _highestSampler, hakios_metal_error());
		hakios_metal_cb_refuse(cb, hakios_metal_error());
	}
}

/* Metal counts threads here and threadgroups above; a grid that does not divide evenly is refused rather than rounded,
 * because rounding would run threads the application did not ask for (hakios-metal has no partial-group support) */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (size.width == 0 || size.height == 0 || size.depth == 0 || threads.width % size.width != 0 ||
	    threads.height % size.height != 0 || threads.depth % size.depth != 0) {
		hm_print("refused: %lux%lux%lu threads do not divide into groups of %lux%lux%lu; the command buffer is failed\n",
			 (unsigned long)threads.width, (unsigned long)threads.height, (unsigned long)threads.depth,
			 (unsigned long)size.width, (unsigned long)size.height, (unsigned long)size.depth);
		hakios_metal_cb_refuse([_commandBuffer hakiosCommandBuffer], "a thread grid that does not divide into its threadgroups");
		return;
	}
	groups = MTLSizeMake(threads.width / size.width, threads.height / size.height, threads.depth / size.depth);
	[self dispatchThreadgroups:groups threadsPerThreadgroup:size];
}

/* An indirect dispatch reads its grid out of GPU memory as it runs (CP_EXEC_CS_INDIRECT): an earlier dispatch may
 * write it, so nothing here reads it; the core copies it where the kernel's own grid constants load from */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)size
{
	[self hakiosDispatch:MTLSizeMake(0, 0, 0) indirect:buffer offset:offset threads:size];
}

/*
 * Served by construction, every one of these: hakios-metal invalidates the GPU's caches before each dispatch and
 * flushes them after it, one queue runs its command buffers in commit order, and every allocation is resident for its
 * whole life. A barrier, a fence or a residency request asks for an ordering that is already the only one there is.
 */
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { (void)scope; }
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; }
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }

/* abstract in _MTLCommandEncoder (inheriting it aborts); a packing hint the compiler decides for itself here */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

/* The three the AGX compute context answers and <MTLComputeCommandEncoderSPI> declares (a protocol not in this
 * process): substreams are an Apple GPU's several independent streams, ordered by progress counters. There is one
 * stream here, replayed in record order, so selecting another cannot move work, a signal has nobody to reach and a
 * wait is already satisfied -- stricter ordering than asked for, which is the safe direction. A non-zero substream is
 * the case where that argument stops being true, hence the line. */
- (void)setSubstream:(unsigned)substream
{
	if (substream != 0) {
		HM_ONCE("a dispatch was directed to substream %u; one stream here, so it runs in record order instead\n", substream);
	}
}
- (void)signalProgress:(unsigned)value { (void)value; }
- (void)waitForProgress:(unsigned)value { (void)value; }

/* function tables, acceleration structures, stage-in regions and indirect command buffers are declared by
 * <MTLComputeCommandEncoder> and refused through -forwardInvocation: above, by name */

- (void)endEncoding
{
	/* the bindings were handed to hakios-metal at each dispatch, which holds them until the GPU is done */
	[_scratch release];
	_scratch = nil;
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

/* ============================================================================================================
 * The render pipeline state: one linked vertex + fragment program
 * ============================================================================================================ */

/* --- CoreAnimation's path renderer: where its coverage mask can be other than 0 (plugin/ca_paths.h says what and why)
 * ---------------------------------------------------------------------------------------------------------------------
 * The home screen's main pass, path_blit and path_clear over the whole screen for each stripe of the wallpaper: 36 ms on
 * the GPU; cut to the map, 18 (metal_gmem_cycle=0,256@20, logs/075602-run.log), 220 of their 480 draws in 2 s left out
 * and the rest cut to some 53 rectangles each. The picture is the same to the pixel. Boot-arg metal_paths=0 draws them as
 * CoreAnimation asks. */
#define HM_MASK_CUT_MAX 512         /* rectangles a cut draw may have; more and it goes as it is */


static BOOL
hm_paths_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = !(sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_paths=0") != NULL);
	}
	return on == 1;
}

/* a blend that leaves the attachment as it was where the fragment's colour is 0: the source times anything is 0, so an
 * addition (or the source taken from the destination) with a destination factor that is 1 for a source of 0 */
static BOOL
hm_blend_keeps_on_zero(MTLRenderPipelineColorAttachmentDescriptor *c)
{
	if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid || [c writeMask] == MTLColorWriteMaskNone) return YES;
	if (![c isBlendingEnabled]) return NO;
	const MTLBlendOperation ops[2] = {[c rgbBlendOperation], [c alphaBlendOperation]};
	const MTLBlendFactor dst[2] = {[c destinationRGBBlendFactor], [c destinationAlphaBlendFactor]};
	for (int i = 0; i < 2; i++) {
		if (ops[i] != MTLBlendOperationAdd && ops[i] != MTLBlendOperationReverseSubtract) return NO;
		if (dst[i] != MTLBlendFactorOne && dst[i] != MTLBlendFactorOneMinusSourceAlpha && dst[i] != MTLBlendFactorOneMinusSourceColor) return NO;
	}
	return YES;
}

/* what a pipeline is to the path renderer, by its functions' names; WRITES the attachments it writes */
static void
hm_path_judge(MTLRenderPipelineDescriptor *d, unsigned writes, unsigned *role, unsigned *shift, BOOL *keeps, BOOL *zeroes)
{
	NSString *v = [[d vertexFunction] name], *f = [[d fragmentFunction] name];
	MTLRenderPipelineColorAttachmentDescriptor *mask = [[d colorAttachments] objectAtIndexedSubscript:CA_PATHS_MASK];

	*role = CA_PATH_NONE, *shift = 0, *keeps = NO, *zeroes = NO;
	if (v == nil || f == nil || !(writes >> CA_PATHS_MASK & 1)) {
		return;
	}
	if ([v hasPrefix:@"path_rect_vert"] && [f hasPrefix:@"path_rect_frag"]) {
		*role = CA_PATH_RECT;
	} else if ([v hasPrefix:@"path_cubic_vert_0"] && [f hasPrefix:@"path_cubic_frag"]) {
		*role = CA_PATH_CUBIC, *shift = 1;   /* (each cubic in two pieces: the instance over 2 is the cubic) */
	} else if ([v hasPrefix:@"path_cubic_vert_1"] && [f hasPrefix:@"path_cubic_frag"]) {
		*role = CA_PATH_CUBIC, *shift = 3;   /* (in eight) */
	} else if ([v hasPrefix:@"path_blit_vert"] && [f hasPrefix:@"path_blit_frag"]) {
		*role = CA_PATH_BLIT;
	} else if ([v hasPrefix:@"path_blit_vert"] && [f hasPrefix:@"path_clear_frag"] && writes == 1u << CA_PATHS_MASK) {
		*role = CA_PATH_CLEAR;
	}
	*zeroes = (*role == CA_PATH_BLIT || *role == CA_PATH_CLEAR) && ![mask isBlendingEnabled] && ([mask writeMask] & MTLColorWriteMaskRed) != 0;
	if (*role == CA_PATH_BLIT) {
		/* every colour it writes kept where the coverage is 0, and the mask either written 0 (where it is 0) or kept */
		*keeps = *zeroes || hm_blend_keeps_on_zero(mask);
		for (unsigned i = 0; i < 8; i++) {
			if (i != CA_PATHS_MASK && (writes >> i & 1) && !hm_blend_keeps_on_zero([[d colorAttachments] objectAtIndexedSubscript:i])) *keeps = NO;
		}
	}
	if (*role == CA_PATH_CLEAR) {
		*keeps = *zeroes;   /* (0 written where it is 0) */
	}
	if ([v hasPrefix:@"path_"]) {
		hm_print("paths: %s+%s is %s: writes %#x; the mask %s, write mask %#lx; %s%s\n", [v UTF8String], [f UTF8String],
			 (const char *[]){"none of the four", "path_rect", "path_cubic", "path_blit", "path_clear"}[*role], writes,
			 [mask isBlendingEnabled] ? "blended" : "not blended", (unsigned long)[mask writeMask],
			 *keeps ? "cut to the map" : "drawn as it is", *zeroes ? ", the mask 0 after it" : "");
	}
}

/* the map at an encoder's start: when its pass has an attachment for the mask, every column of every band unless the
 * pass clears the mask to 0 */
static void
hm_mask_begin(const struct hakios_metal_render_pass *pass, struct ca_paths_map *map)
{
	const struct hakios_metal_color_attachment *a = &pass->more[CA_PATHS_MASK - 1];

	memset(map, 0, sizeof(*map));
	if (!hm_paths_on() || (hm_gmem_off() & 256) != 0 || a->texture == NULL) {   /* (metal_gmem_off's 256: as metal_paths=0, to cycle) */
		return;
	}
	const unsigned w = MAX(1u, hakios_metal_texture_width(a->texture) >> a->level), h = MAX(1u, hakios_metal_texture_height(a->texture) >> a->level);
	const BOOL cleared = a->load_action == 2 && a->clear_color[0] == 0;

	ca_paths_begin(map, w, h, cleared);
	static unsigned told;
	if (told < 3) {
		told++;
		hm_print("paths: a pass with a mask attachment, %ux%u: %u bands, %s; attachments 0 format %u load %u store %u, 1 format %u load %u "
			 "store %u, 2 format %u load %u store %u\n", w, h, map->bands, cleared ? "cleared" : "every column marked",
			 pass->color0 ? hakios_metal_texture_format(pass->color0) : 0, pass->load_action, pass->store_action,
			 pass->more[0].texture ? hakios_metal_texture_format(pass->more[0].texture) : 0, pass->more[0].load_action, pass->more[0].store_action,
			 hakios_metal_texture_format(a->texture), a->load_action, a->store_action);
	}
}

/* NEED bytes of the vertex stage's buffer I from its offset, or NULL */
static const void *
hm_vs_bytes(hakios_metal_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned i, uint64_t need)
{
	if (i >= count || vs[i] == NULL || hakios_metal_buffer_contents(vs[i]) == NULL || hakios_metal_buffer_length(vs[i]) < offsets[i] + need) return NULL;
	return (const uint8_t *)hakios_metal_buffer_contents(vs[i]) + offsets[i];
}

@implementation HakiosMetalRenderPipelineState

/* the base declares the public protocol itself; declared again so that a conformsToProtocol: is a static yes whatever
 * this Metal's adoption list says, as the sampler does */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderPipelineState), "MTLRenderPipelineState");
}

/* boot-arg metal_trace_release (a diagnostic): the release that frees a render pipeline state says so, with its label
 * and who called -- each frame as its image and the offset in it, for the host to name (ipsw dyld a2s). A state freed
 * while a client still draws with it is otherwise seen only as some other object at its address. */
- (oneway void)release
{
	static int traced = -1;

	if (traced < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		traced = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_trace_release") != NULL;
	}
	if (traced && [self retainCount] == 1) {
		char what[128];
		NSString *label = [(id<MTLRenderPipelineState>)self label];
		snprintf(what, sizeof(what), "trace: freeing render pipeline state %p \"%s\":", (void *)self,
			 label != nil ? [label UTF8String] : "-");
		hm_print_callers(what);
	}
	[super release];
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device program:(hakios_metal_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	/* the designated initialiser, given a descriptor -newRenderPipelineStateWithDescriptor:error: has already checked
	 * (non-nil, the right class, no tessellation-with-ICB): it keeps the label (copied) and the device, reads
	 * supportIndirectCommandBuffers, textureWriteRoundingMode and meshFunction (nil here), and answers <MTLRenderPipelineState> from them */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_program_free(program);
		return nil;
	}
	_hakiosDevice = [device retain];
	_program = program;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_colorWrites = hakios_metal_program_color_writes(program);
	hm_path_judge(descriptor, _colorWrites, &_pathRole, &_pathShift, &_pathKeepsOnZero, &_pathZeroes);
	return self;
}

- (unsigned)hakiosPathRole { return _pathRole; }
- (unsigned)hakiosPathShift { return _pathShift; }
- (BOOL)hakiosPathKeepsOnZero { return _pathKeepsOnZero; }
- (BOOL)hakiosPathZeroes { return _pathZeroes; }
- (unsigned)hakiosColorWrites { return _colorWrites; }

- (void)dealloc
{
	for (id v in [_specialised objectEnumerator]) {
		if ([v isKindOfClass:[NSValue class]]) hakios_metal_program_free((hakios_metal_program *)[v pointerValue]);
	}
	[_specialised release];
	[_fsAir release];
	[_hakiosLinked release];
	[_hakiosAdditional release];
	[_hakiosDescriptor release];
	if (_program != NULL) {
		hakios_metal_program_free(_program);   /* a draw in flight keeps its own reference */
	}
	[_hakiosDevice release];
	[super dealloc];
}

- (hakios_metal_program *)hakiosProgram { return _program; }

/* boot-arg metal_nospec: every draw with the pipeline's own program, no uber shader specialised */
static BOOL
hm_spec_off(void)
{
	static int off = -1;

	if (off < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		off = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_nospec") != NULL;
	}
	return off != 0;
}

/* metal_speccap=N: the contents of an uber shader's deciding bytes a pipeline keeps a program for (1024 when absent, 64 until
 * 2026-12-07; at most 4096). Past them its draws take the uber shader itself, several ms each: run 231748 had its 64 compiled (1 ms
 * each, from the stage cache) and then drew 1472 draws on the uber shader, one of the deciding bytes taking more values than that;
 * with 1024 (runs 232923, 233622) 356 and then 189, the rest waiting for a first compile */
static unsigned
hm_spec_cap(void)
{
	static int cap = -1;

	if (cap < 0) {
		char args[1024] = {0}, *at;
		size_t size = sizeof(args) - 1;

		cap = 1024;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_speccap=")) != NULL) {
			cap = atoi(at + strlen("metal_speccap="));
			if (cap < 1) cap = 1024;
			if (cap > 4096) cap = 4096;
		}
	}
	return (unsigned)cap;
}

/* boot-arg metal_specsync=N (3 by default since run 010531 -- uber draws 148 -> 6, its 56k slow passes 12 -> 3, and a person
 * watching saw no glitch and no jitter at the first Control Center and Spotlight; 0: off, as before): 1 compiles an uber pipeline's new content in the draw that first needs it,
 * not behind it on a queue, once the compiles so far have shown themselves cheap (hm_spec_cheap); 2 asks for the bytes that
 * choose the path when the pipeline is made, not at its first draw; 3: the fold at the first draw as with 0, and a new content's program is taken from the
 * stage cache in the draw that first needs it (never compiled there: a content not in the cache is queued as with 0). The variants that drew 1072 of 1271 uber draws of run
 * 144100 on the uber shader (37 to 62 ms a pass) took 1 ms each to compile: it is the time they wait on their utility queues,
 * behind 0.15-1 s translations of the uber shader, that leaves the frames (fps: ... uber shader fallbacks) */
static unsigned
hm_spec_sync(void)
{
	static int sync = -1;

	if (sync < 0) {
		char args[1024] = {0}, *at;
		size_t size = sizeof(args) - 1;

		sync = 3;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_specsync=")) != NULL) {
			sync = atoi(at + strlen("metal_specsync="));
			if (sync < 0) sync = 3;
		}
	}
	return (unsigned)sync;
}

/* the last HM_SPEC_CHEAP_N programs of any uber pipeline took HM_SPEC_CHEAP_US or less to compile (the stage cache's hits: a
 * file read; a miss is 64 to 480 ms and 1 s at most, which a frame must not wait for) */
#define HM_SPEC_CHEAP_N 4
#define HM_SPEC_CHEAP_US 4000
static BOOL
hm_spec_cheap(void)
{
	BOOL cheap = YES;

	pthread_mutex_lock(&hm_spec_stat.lock);
	if (hm_spec_stat.total < HM_SPEC_CHEAP_N) cheap = NO;
	for (unsigned i = 0; cheap && i < HM_SPEC_CHEAP_N; i++) {
		cheap = hm_spec_stat.recent[(hm_spec_stat.total - 1 - i) % 8] <= (uint32_t)HM_SPEC_CHEAP_US * 1000;
	}
	pthread_mutex_unlock(&hm_spec_stat.lock);
	return cheap;
}

/* a program compiled: WAIT ns on its queue (0 in a draw), COMPILE ns compiling; INDRAW when it was the draw that compiled it */
static void
hm_spec_compiled(uint64_t wait, uint64_t compile, BOOL inDraw)
{
	pthread_mutex_lock(&hm_spec_stat.lock);
	hm_spec_stat.recent[hm_spec_stat.total++ % 8] = (uint32_t)MIN(compile, (uint64_t)UINT32_MAX);
	if (inDraw) {
		hm_spec_stat.inDraw++;
		hm_spec_stat.drawNs += compile;
		if (compile > hm_spec_stat.drawMax) hm_spec_stat.drawMax = compile;
	} else {
		hm_spec_stat.compiled++;
		hm_spec_stat.waitNs += wait, hm_spec_stat.compNs += compile;
		if (wait > hm_spec_stat.waitMax) hm_spec_stat.waitMax = wait;
		if (compile > hm_spec_stat.compMax) hm_spec_stat.compMax = compile;
	}
	pthread_mutex_unlock(&hm_spec_stat.lock);
}

static uint64_t
hm_spec_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* An uber shader -- a fragment stage of thousands of instructions that reads a small constant buffer -- takes its path
 * through them by that buffer's bytes in every fragment: CoreAnimation's fixed_frag_lph_cpf is 15 000 instructions and
 * one of its draws took 9.6 ms over 1.2 million pixels with its textures' reads gone or not, when the path its
 * configuration takes is 16 to 48 instructions. Such a pipeline keeps its fragment function so that a program can be
 * compiled for each content of the buffer (hakios_metal_program_specialize). */
- (BOOL)hakiosCanSpecialise { return _specBinding >= 0 && _specialised != nil; }

- (void)hakiosKeepFragment:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count
{
	_specBinding = -1;
	/* (CoreAnimation's uber shaders, in the window server: RenderBox's uber_fragment in iconservicesagent reads its
	 * buffer 6 the same way, and specialised on it drew icons with pieces missing that its own program draws) */
	if (hm_spec_off() || hakios_metal_program_stage_words(_program, 1) < 4096 || !hm_window_server()) return;
	/* a pipeline that links functions (a visible function table's) is specialised by hakios_metal_program_specialize_part from the
	 * fragment function alone, which would find its calls through the table unlinked and refuse every content */
	if ([_hakiosLinked count] != 0) return;
	for (unsigned i = 0; i < hakios_metal_program_resource_count(_program, 1); i++) {
		unsigned kind, index, size;

		if (hakios_metal_program_resource(_program, 1, i, &kind, &index, &size) == 0 && kind == HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER &&
		    size != 0 && size <= 256 && (_specBinding < 0 || (unsigned)index < (unsigned)_specBinding)) {
			_specBinding = (int)index;
			_specLength = size;
		}
	}
	if (_specBinding < 0) return;
	_fsAir = [air retain];
	_fsConstantCount = count < 64 ? count : 64;
	memcpy(_fsConstants, constants, _fsConstantCount * sizeof(*constants));
	_specialised = [[NSMutableDictionary alloc] init];
	/* (2 only: with 3 every pipeline made asked for its fold -- 9 folds of 4.5 s CPU against 1, run 012737 -- and the light
	 * windows ran some 3 fps under 0's, 41.9-44.5 against 46.6; 3 folds at the first draw, as 0 does) */
	if (hm_spec_sync() == 2) [self hakiosAskFold];
}

/* the program for a draw whose fragment buffers are BUFFERS: the one compiled for what the deciding buffer holds, or
 * the pipeline's own while that one compiles (on queues of their own: a compilation is 0.4 s on the host and 1 to 2.5 s
 * on the phone, and a frame must not wait for it). HM_SPEC_QUEUES of them, a variant to each in turn: Settings asked
 * for 140 in a minute, one queue took them one after another, and its draws went unspecialised (3 to 8 ms each instead
 * of tens of microseconds) all that time; every thread has its own compiler (hakios-metal's compiler.cpp), so they
 * compile at once on the cores the window server leaves. 64 contents at most a pipeline; past them the pipeline's own. */
#define HM_SPEC_QUEUES 3
/* the queue the next compile is given to (HM_SPEC_QUEUES of them, in turn) */
static dispatch_queue_t
hm_spec_queue(void)
{
	static dispatch_queue_t compiling[HM_SPEC_QUEUES];
	static unsigned turn;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		for (unsigned i = 0; i < HM_SPEC_QUEUES; i++) {
			/* (utility: three threads compiling for tens of seconds at the window server's own priority took the cores its
			 * frames are encoded on -- 45 s of compile in a boot, run C, with frames of 90 to 190 us a draw) */
			compiling[i] = dispatch_queue_create("hakios.metal.specialise", dispatch_queue_attr_make_with_qos_class(
				DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
		}
	});
	return compiling[__atomic_fetch_add(&turn, 1, __ATOMIC_RELAXED) % HM_SPEC_QUEUES];
}

/* boot-arg metal_fold_cache=0 (on by default; 0: every boot translates each uber shader's fold again, as before). The fold of an
 * uber shader (hakiosAskFold) is a translation of its fragment function on a utility queue, 0.7 to 2.5 s on the phone, and every
 * draw of that pipeline waits for it on the uber shader itself at 3 to 8 ms a draw: run 093949 drew 127 of its uber draws so
 * (fallbacks: 127 "with the bytes that choose not known yet", 0 for the compiles), run 000542 62, run 001731 115. The fold is a
 * function of the AIR, the constants and the binding alone, so it is kept in HAKIOS_METAL_CACHE/folds, keyed by the OS build
 * and those, and read back by the first draw (a 256-byte file, no translation) at the next start. Only a fold the compiler
 * said is kept (ok == 0); the programs themselves are still compiled as before. */
static BOOL
hm_fold_cache_on(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_fold_cache=0") ? 0 : 1;
		hm_print("metal_fold_cache=%d (the uber shaders' folds kept in HAKIOS_METAL_CACHE/folds)\n", on);
	}
	return on != 0;
}

static const char *
hm_fold_dir(void)
{
	static char dir[512];
	static dispatch_once_t once;
	static BOOL ok;

	dispatch_once(&once, ^{
		ok = stitch_cache_subdir(getenv("HAKIOS_METAL_CACHE"), "folds", dir, sizeof(dir)) == 0;
	});
	return ok ? dir : NULL;
}

/* the LC_UUID of the image the fold's translator (hakios_metal_function_control_bytes) is in. The fold is OUR translator's output,
 * not Apple's: a build whose analysis marks other bytes must not read an older build's fold (a byte left out of the fold is not in
 * the specialised program's key, and two contents that differ there would share one program: wrong pixels). Every build has its
 * own UUID, so a new plug-in translates its folds once again; all zero when it cannot be read (then "fold1" alone, as a key) */
static void
hm_fold_translator_uuid(uint8_t uuid[16])
{
	Dl_info info;

	memset(uuid, 0, 16);
	if (dladdr((const void *)&hakios_metal_function_control_bytes, &info) == 0 || info.dli_fbase == NULL) return;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)info.dli_fbase;
	if (mh->magic != MH_MAGIC_64) return;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_UUID) {
			memcpy(uuid, ((const struct uuid_command *)lc)->uuid, 16);
			return;
		}
	}
}

/* the key of a fold: its version, the translator's build (its image's UUID), the OS build, the binding and length, the fragment's AIR
 * (its 128-bit hash) and the constants it was translated with (each field: the constants are a struct with padding) */
static void
hm_fold_key(struct stitch_key *key, NSData *air, const hakios_metal_constant *constants, unsigned count, int binding, unsigned length)
{
	static uint8_t uuid[16];
	static dispatch_once_t once;

	dispatch_once(&once, ^{ hm_fold_translator_uuid(uuid); });
	stitch_key_init(key);
	stitch_key_str(key, "fold1");
	stitch_key_bytes(key, uuid, sizeof(uuid));
	stitch_key_str(key, hm_stitch_os_build());
	stitch_key_u64(key, (uint64_t)binding);
	stitch_key_u64(key, length);
	stitch_key_bytes(key, [air bytes], [air length]);
	stitch_key_u64(key, count);
	for (unsigned i = 0; i < count; i++) {
		stitch_key_u64(key, constants[i].index);
		stitch_key_u64(key, constants[i].bits);
		stitch_key_u64(key, constants[i].bits_hi);
	}
}

/* YES, with FOLD filled in, when the cache holds this fold; NO otherwise (also when the cache is off or has no directory) */
static BOOL
hm_fold_load(NSData *air, const hakios_metal_constant *constants, unsigned count, int binding, unsigned length, uint8_t *fold)
{
	const char *dir = hm_fold_cache_on() ? hm_fold_dir() : NULL;
	struct stitch_key key;
	uint8_t *data = NULL;
	size_t n = 0;
	const char *why = "";
	BOOL hit = NO;

	if (dir == NULL) return NO;
	hm_fold_key(&key, air, constants, count, binding, length);
	if (!key.failed && stitch_cache_load(dir, &key, &data, &n, &why) == 0) {
		hit = n == length;
		if (hit) memcpy(fold, data, length);
		free(data);
	}
	stitch_key_free(&key);
	return hit;
}

static void
hm_fold_save(NSData *air, const hakios_metal_constant *constants, unsigned count, int binding, unsigned length, const uint8_t *fold)
{
	const char *dir = hm_fold_cache_on() ? hm_fold_dir() : NULL;
	struct stitch_key key;

	if (dir == NULL) return;
	hm_fold_key(&key, air, constants, count, binding, length);
	if (!key.failed) stitch_cache_save(dir, &key, fold, length);
	stitch_key_free(&key);
}

/* the bytes that choose the path, asked for once (a translation of the uber shader on a queue of the compiles: the frames
 * meanwhile are drawn by the pipeline's own program); with metal_specsync=2 when the pipeline is made, by the first draw
 * otherwise. Answers whether it was asked now. A fold the cache holds (metal_fold_cache) is taken here, at once: the draw
 * that asks is not a fallback then */
- (BOOL)hakiosAskFold
{
	BOOL ask = NO;
	@synchronized(self) {
		if (!_specFoldKnown && !_specFoldAsked) _specFoldAsked = ask = YES;
	}
	if (!ask) return NO;
	uint8_t kept[256];
	if (hm_fold_load(_fsAir, _fsConstants, _fsConstantCount, _specBinding, _specLength, kept)) {
		@synchronized(self) {
			memcpy(_specFold, kept, _specLength);
			_specFoldKnown = YES;
		}
		if (hm_fps_on()) hm_print("specialise: %s: its fold of %u bytes from the cache (metal_fold_cache)\n", hakios_metal_program_name(_program), _specLength);
		return NO;
	}
	const uint64_t asked = hm_spec_now();
	[self retain];
	dispatch_async(hm_spec_queue(), ^{
		uint8_t fold[256];
		static int whole = -1;
		if (whole < 0) whole = hm_boot_arg_set("metal_spec_whole=1");
		int ok = !whole ? hakios_metal_function_control_bytes([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
								      (unsigned)_specBinding, _specLength, fold) : -1;
		unsigned control = 0;
		for (unsigned i = 0; i < _specLength; i++) {
			if (ok != 0) fold[i] = 1;   /* (not said: every byte, as before) */
			control += fold[i] != 0;
		}
		if (ok == 0) hm_fold_save(_fsAir, _fsConstants, _fsConstantCount, _specBinding, _specLength, fold);   /* (metal_fold_cache) */
		if (hm_fps_on()) {
			hm_print("specialise: %s: %u of the %u bytes of its buffer %d choose its path%s\n", hakios_metal_program_name(_program),
				 control, _specLength, _specBinding, ok != 0 ? (whole ? " (metal_spec_whole=1)" : " (not said: all of them)") : "");
		}
		@synchronized(self) {
			memcpy(_specFold, fold, _specLength);
			_specFoldKnown = YES;
		}
		const uint64_t took = hm_spec_now() - asked;
		pthread_mutex_lock(&hm_spec_stat.lock);
		hm_spec_stat.folds++;
		hm_spec_stat.foldNs += took;
		if (took > hm_spec_stat.foldMax) hm_spec_stat.foldMax = took;
		pthread_mutex_unlock(&hm_spec_stat.lock);
		[self release];
	});
	return YES;
}

- (hakios_metal_program *)hakiosProgramFor:(hakios_metal_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count
{
	if (_specBinding < 0) return _program;
	if ((unsigned)_specBinding >= count || buffers[_specBinding] == NULL) {
		if (_specialised != nil) __atomic_fetch_add(&hm_spec_why[3], 1, __ATOMIC_RELAXED);
		return _program;
	}
	const uint8_t *bytes = (const uint8_t *)hakios_metal_buffer_contents(buffers[_specBinding]);
	const uint64_t length = hakios_metal_buffer_length(buffers[_specBinding]), at = offsets[_specBinding];
	if (bytes == NULL || at > length || length - at < _specLength) {
		if (_specialised != nil) __atomic_fetch_add(&hm_spec_why[4], 1, __ATOMIC_RELAXED);
		return _program;
	}
	[self hakiosAskFold];
	if (!_specFoldKnown) {
		__atomic_fetch_add(&hm_spec_why[0], 1, __ATOMIC_RELAXED);
		return _program;
	}
	uint8_t chosen[256];
	for (unsigned i = 0; i < _specLength; i++) chosen[i] = _specFold[i] != 0 ? bytes[at + i] : 0;
	NSData *key = [NSData dataWithBytes:chosen length:_specLength];
	hakios_metal_program *found = _program;
	BOOL start = NO, capped = NO;

	@synchronized(self) {
		id have = [_specialised objectForKey:key];

		if ([have isKindOfClass:[NSValue class]]) {
			found = (hakios_metal_program *)[have pointerValue];
		} else if (have == nil && [_specialised count] < hm_spec_cap()) {
			[_specialised setObject:[NSNull null] forKey:key];
			start = YES;
		} else if (have == nil) {
			capped = YES;
			if (!_specCapSaid && hm_fps_on()) {
				/* (once a pipeline: what fills its 64 -- contents still compiling, programs, and the last content's bytes) */
				unsigned pending = 0, programs = 0;
				char hex[2 * 256 + 1] = "";
				for (id v in [_specialised objectEnumerator]) {
					if ([v isKindOfClass:[NSValue class]]) programs++;
					else pending++;
				}
				for (unsigned i = 0; i < _specLength && i < 256; i++) snprintf(hex + 2 * i, 3, "%02x", chosen[i]);
				_specCapSaid = YES;
				hm_print("specialise: %s (pipeline %p): %u contents taken (%u programs, %u still compiling) at a new one: %s\n",
					 hakios_metal_program_name(_program), (void *)self, hm_spec_cap(), programs, pending, hex);
			}
		}
	}
	if (start && (hm_spec_sync() == 1 || hm_spec_sync() == 2) && hm_spec_cheap()) {
		/* (metal_specsync: here and now, as cheap as the last ones were: the frame is not drawn by the uber shader meanwhile) */
		const uint64_t t0 = hm_spec_now();
		hakios_metal_program *p = hakios_metal_program_specialize_part(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
									      _fsConstantCount, (unsigned)_specBinding, [key bytes], _specFold,
									      [key length]);
		const uint64_t took = hm_spec_now() - t0;

		if (p == NULL) {
			hm_print("specialise: %s for its buffer %d: %s; its own program goes on\n", hakios_metal_program_name(_program), _specBinding,
				 hakios_metal_error());
			__atomic_fetch_add(&hm_spec_why[1], 1, __ATOMIC_RELAXED);
			return _program;
		}
		hm_spec_compiled(0, took, YES);
		@synchronized(self) {
			[_specialised setObject:[NSValue valueWithPointer:p] forKey:key];
		}
		return p;
	}
	if (start && hm_spec_sync() >= 3) {
		/* (metal_specsync=3: from the stage cache in the draw -- a file read and a link, ~1 ms -- never a compile: a content
		 * no cache holds goes on to the queue below, as with 0) */
		const uint64_t t0 = hm_spec_now();
		hakios_metal_program *p = hakios_metal_program_specialize_cached(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
										 _fsConstantCount, (unsigned)_specBinding, [key bytes], _specFold,
										 [key length]);

		if (p != NULL) {
			hm_spec_compiled(0, hm_spec_now() - t0, YES);
			@synchronized(self) {
				[_specialised setObject:[NSValue valueWithPointer:p] forKey:key];
			}
			return p;
		}
	}
	if (start) {
		const uint64_t queued = hm_spec_now();
		[self retain];
		dispatch_async(hm_spec_queue(), ^{
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			hakios_metal_program *p = hakios_metal_program_specialize_part(_program, [_fsAir bytes], [_fsAir length], _fsConstants,
										      _fsConstantCount, (unsigned)_specBinding, [key bytes], _specFold,
										      [key length]);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			if (p == NULL) {
				hm_print("specialise: %s for its buffer %d: %s; its own program goes on\n", hakios_metal_program_name(_program), _specBinding,
					 hakios_metal_error());
			} else if (hm_fps_on()) {
				/* (and what it was compiled from, for metal/tools/sweep on the host: -f fnv:HEX, -k BINDING=the
				 * bytes in hex, -c each constant as INDEX=0xBITS) */
				char what[512];
				size_t n = 0;
				const uint8_t *k = [key bytes];
				for (NSUInteger i = 0; i < [key length] && n + 3 < sizeof(what); i++) n += (size_t)snprintf(what + n, sizeof(what) - n, "%02x", k[i]);
				for (unsigned i = 0; i < _fsConstantCount && n + 24 < sizeof(what); i++) {
					n += (size_t)snprintf(what + n, sizeof(what) - n, " %u=%llx", _fsConstants[i].index, (unsigned long long)_fsConstants[i].bits);
					if (_fsConstants[i].bits_hi != 0) n += (size_t)snprintf(what + n, sizeof(what) - n, " %u.hi=%llx", _fsConstants[i].index, (unsigned long long)_fsConstants[i].bits_hi);
				}
				uint64_t fnv = 0xcbf29ce484222325ull;
				const uint8_t *a = [_fsAir bytes];
				for (NSUInteger i = 0; i < [_fsAir length]; i++) fnv = (fnv ^ a[i]) * 0x100000001b3ull;
				/* (boot-arg metal_air_dump=1: the module itself, once for each, in lines of 400 bytes as hex --
				 * "airdump: FNV LENGTH OFFSET HEX" -- for the host to put together again: CoreAnimation builds its uber
				 * shader at run time, and no metallib on the disk holds it. 400 bytes a line: the console cuts a line at
				 * 1022 characters, and 480 lost the last three of each) */
				static uint64_t dumped[8];
				static int dump = -1;
				if (dump < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					dump = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_air_dump=1") != NULL;
				}
				for (unsigned d = 0; dump && d < 8; d++) {
					if (dumped[d] == fnv) break;
					if (dumped[d] != 0) continue;
					dumped[d] = fnv;
					for (NSUInteger off = 0; off < [_fsAir length]; off += 400) {
						char hex[801];
						const NSUInteger end = MIN([_fsAir length], off + 400);
						for (NSUInteger i = off; i < end; i++) snprintf(hex + 2 * (i - off), 3, "%02x", a[i]);
						hm_print("airdump: %016llx %lu %lu %s\n", (unsigned long long)fnv, (unsigned long)[_fsAir length], (unsigned long)off, hex);
					}
					break;
				}
				hm_print("specialise: %s for %u bytes of its buffer %d: %u instruction words, not %u, in %.0f ms; from AIR of %lu bytes "
					 "fnv %016llx, %s\n", hakios_metal_program_name(_program), _specLength, _specBinding, hakios_metal_program_stage_words(p, 1),
					 hakios_metal_program_stage_words(_program, 1), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
					 (unsigned long)[_fsAir length], (unsigned long long)fnv, what);
			}
			if (p != NULL) {
				hm_spec_compiled((uint64_t)(t0.tv_sec * 1000000000ll + t0.tv_nsec) - queued,
						 (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)), NO);
			}
			@synchronized(self) {
				if (p != NULL) [_specialised setObject:[NSValue valueWithPointer:p] forKey:key];
			}
			[self release];
		});
	}
	if (found == _program) __atomic_fetch_add(&hm_spec_why[capped ? 2 : 1], 1, __ATOMIC_RELAXED);
	return found;
}

/* The base's uniqueIdentifier is a nil-stub and its gpuResourceID is the resourceIndex ivar (0): a pipeline would be
 * told apart from every other by nothing. Answered from the textures' counter, for the same reason (never 0, never an
 * address). Matters only to argument buffers and indirect command buffers, neither of which is here. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _hakiosUniqueIdentifier };

	return rid;
}

@end

/* function pointers from render: visible function tables and their handles, on the render pipeline state and the render
 * encoder (supportsFunctionPointersFromRender, on by default; metal_caps_set=supportsFunctionPointersFromRender=0 turns it off) */
#include "hm_fnptr.inc"

/* ============================================================================================================
 * The render encoder: one colour attachment, state by value, each draw one pass of hakios-metal's
 * ============================================================================================================ */

@implementation HakiosMetalRenderCommandEncoder

/* The public protocol is defined only in the AGX bundle on this phone (as MTLComputeCommandEncoder is); the @protocol()
 * reference compiles it into this image, and the catch-all finds every member's encoding through it. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderCommandEncoder), "MTLRenderCommandEncoder");
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	NSMethodSignature *s = [super methodSignatureForSelector:sel];

	return s != nil ? s : hm_signature([self class], sel);
}

/* A refused binding or state (tile buffers, function tables, imageblocks ...) is remembered and the next draw is FAILED
 * by it, as the compute encoder does: a pass drawn without one of its inputs draws something, and that something would
 * look like a result. */
- (void)forwardInvocation:(NSInvocation *)invocation
{
	hm_forward(self, invocation);
	if (_refused[0] == '\0') {
		snprintf(_refused, sizeof(_refused), "-%s was refused on this encoder", sel_getName([invocation selector]));
	}
}

/* Reached for the 34 methods _MTLCommandEncoder declares ABSTRACT (their bodies are doesNotRecognizeSelector:): the
 * object and mesh stage setters, invalidateCompressedTexture: and setThreadgroupPackingDisabled: (overridden below).
 * They are members of <MTLRenderCommandEncoder>, so the usual sentence would be false; this one says what they are. */
- (void)doesNotRecognizeSelector:(SEL)sel
{
	hm_refusal(self, sel, hm_protocol_signature([self class], sel) != nil
			       ? "is abstract in Metal's _MTLCommandEncoder (an object/mesh stage or compressed-texture method); "
				 "mesh shading is not served here, and it raises as Metal's own body does"
			       : "is declared by no protocol in this process and implemented by nothing in its class chain; it raises");
	[super doesNotRecognizeSelector:sel];
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture
{
	return [self initWithHakiosCommandBuffer:commandBuffer pass:pass colorTexture:texture sub:NULL];
}

/* where this encoder's work is recorded: the command buffer's, or a sub-encoder's own */
- (hakios_metal_cb *)hakiosCb
{
	return _sub != NULL ? _sub : [_commandBuffer hakiosCommandBuffer];
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture sub:(hakios_metal_cb *)sub
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_sub = sub;
	_colorTexture = [texture retain];
	_pass = *pass;
	_frontFacingWinding = MTLWindingClockwise;   /* Metal's default */
	_vsTexDirty = YES;
	hm_mask_begin(&_pass, &_mask);
	return self;
}

- (void)hakiosTakeResolves:(MTLRenderPassDescriptor *)descriptor
{
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		MTLStoreAction a = [c storeAction];

		if (c == nil || [c texture] == nil || [c resolveTexture] == nil) {
			continue;
		}
		_resolveFrom[i] = [(HakiosMetalTexture *)[c texture] retain];
		_resolveTo[i] = [(HakiosMetalTexture *)[c resolveTexture] retain];
		_resolveLevel[i] = (unsigned)[c resolveLevel];
		_resolving[i] = a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown;
	}
}

- (void)dealloc
{
	for (unsigned i = 0; i < 8; i++) {
		[_resolveFrom[i] release];
		[_resolveTo[i] release];
	}
	[_colorTexture release];
	[_pipeline release];
	for (unsigned i = 0; i < HM_MAX_BUFFERS; i++) {
		[_vsBuffers[i] release];
		[_fsBuffers[i] release];
	}
	for (unsigned i = 0; i < HM_MAX_TEXTURES; i++) {
		[_fsTextures[i] release];
		[_vsTextures[i] release];
	}
	[_sdfTexture release];
	[_sd3Input release];
	for (unsigned i = 0; i < HM_MAX_SAMPLERS; i++) {
		[_fsSamplers[i] release];
		[_vsSamplers[i] release];
	}
	[_scratch release];
	[_visibilityCounted release];
	ca_paths_end(&_mask);
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }

/* --- the pipeline --- */

- (void)setRenderPipelineState:(id)state
{
	if (state != nil && ![state isKindOfClass:[HakiosMetalRenderPipelineState class]]) {
		static int told;
		char what[160];
		snprintf(what, sizeof(what), "refused: a render pipeline state %p of class %s is not this device's:", (void *)state,
			 class_getName(object_getClass(state)));
		if (told++ < 4) hm_print_callers(what);
		else hm_print("%s\n", what);
		snprintf(_refused, sizeof(_refused), "the render pipeline state is not this device's");
		return;
	}
	[state retain];
	[_pipeline release];
	_pipeline = state;
}

/* --- viewport and scissor: stored, handed to the draw; unset means the whole attachment (znear 0, zfar 1) --- */

- (void)setViewport:(MTLViewport)viewport
{
	_viewport.x = viewport.originX;
	_viewport.y = viewport.originY;
	_viewport.width = viewport.width;
	_viewport.height = viewport.height;
	_viewport.znear = viewport.znear;
	_viewport.zfar = viewport.zfar;
	_hasViewport = YES;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (count != 1 || viewports == NULL) {
		hm_print("refused: %lu viewports; one viewport is served (no viewport arrays, no layer/viewport index output); the next draw is failed\n",
			 (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "%lu viewports were set; one is served", (unsigned long)count);
		return;
	}
	[self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect
{
	_scissor.x = (unsigned)rect.x;
	_scissor.y = (unsigned)rect.y;
	_scissor.width = (unsigned)rect.width;
	_scissor.height = (unsigned)rect.height;
	_hasScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (count != 1 || rects == NULL) {
		hm_print("refused: %lu scissor rectangles; one is served; the next draw is failed\n", (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "%lu scissor rectangles were set; one is served", (unsigned long)count);
		return;
	}
	[self setScissorRect:rects[0]];
}

/* --- the buffer tables, one per stage, stored by index as the compute encoder stores its own --- */

/* a buffer of this device at INDEX of TABLE, or the reason it cannot be; nil unbinds */
- (void)hakiosBind:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index stage:(const char *)stage
	     table:(HakiosMetalBuffer **)table offsets:(uint64_t *)offsets highest:(unsigned *)highest
{
	if (index >= HM_MAX_BUFFERS) {
		hm_print("refused: %s buffer index %lu is past Metal's table of %d\n", stage, (unsigned long)index, HM_MAX_BUFFERS);
		snprintf(_refused, sizeof(_refused), "a %s buffer index past %d", stage, HM_MAX_BUFFERS);
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		hm_print("refused: the %s buffer at index %lu is a %s, not a buffer of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(buffer)));
		snprintf(_refused, sizeof(_refused), "the %s buffer at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	[buffer retain];
	[table[index] release];
	table[index] = buffer;
	offsets[index] = offset;
	if (buffer != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}

- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[self hakiosBind:buffer offset:offset atIndex:index stage:"vertex" table:_vsBuffers offsets:_vsOffsets highest:&_vsHighest];
}

- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[self hakiosBind:buffer offset:offset atIndex:index stage:"fragment" table:_fsBuffers offsets:_fsOffsets highest:&_fsHighest];
}

/* Metal's rule: this moves a buffer already bound at the index, so with nothing bound there is nothing to move */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _vsBuffers[index] != nil) {
		_vsOffsets[index] = offset;
	}
}

- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < HM_MAX_BUFFERS && _fsBuffers[index] != nil) {
		_fsOffsets[index] = offset;
	}
}

- (void)setVertexBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* Metal's shorthand for small constant data: a buffer here, because that is what a stage's binding is: a piece of the
 * command buffer's arena (hm_arena_*), or for more than an arena holds a buffer of its own, the encoder's until
 * -endEncoding; hakios-metal keeps either alive past that until the GPU is done with it. */
- (HakiosMetalBuffer *)hakiosScratch:(const void *)bytes length:(NSUInteger)length stage:(const char *)stage index:(NSUInteger)index
			      offset:(NSUInteger *)offset
{
	HakiosMetalBuffer *arena = [_commandBuffer hakiosArenaBytes:bytes length:length offset:offset];

	if (arena != nil) {
		return arena;
	}
	*offset = 0;
	HakiosMetalBuffer *buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer == nil) {
		snprintf(_refused, sizeof(_refused), "no scratch buffer for %lu %s bytes at index %lu", (unsigned long)length, stage, (unsigned long)index);
		return nil;
	}
	if (_scratch == nil) {
		_scratch = [[NSMutableArray alloc] init];
	}
	[_scratch addObject:buffer];
	[buffer release];
	return buffer;
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	HakiosMetalBuffer *buffer = [self hakiosScratch:bytes length:length stage:"vertex" index:index offset:&offset];

	if (buffer != nil) {
		[self setVertexBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	HakiosMetalBuffer *buffer = [self hakiosScratch:bytes length:length stage:"fragment" index:index offset:&offset];

	if (buffer != nil) {
		[self setFragmentBuffer:buffer offset:offset atIndex:index];
	}
}

/* --- textures and samplers in a render stage: the fragment stage's go to the draw calls (SB6_FS_TEX, the prefetch), the
 * vertex stage's to hakios_metal_cb_set_vertex_textures before each draw (SB6_VS_TEX); one path for both --- */
- (void)hakiosSetTexture:(id)texture atIndex:(NSUInteger)index vertex:(BOOL)vertex
{
	const char *stage = vertex ? "vertex" : "fragment";
	if (index >= HM_MAX_TEXTURES) {
		hm_print("refused: %s texture index %lu is past Metal's table of %d\n", stage, (unsigned long)index, HM_MAX_TEXTURES);
		snprintf(_refused, sizeof(_refused), "a %s texture index past %d", stage, HM_MAX_TEXTURES);
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[HakiosMetalTexture class]]) {
		hm_print("refused: the %s texture at index %lu is a %s, not a texture of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(texture)));
		snprintf(_refused, sizeof(_refused), "the %s texture at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	HakiosMetalTexture **table = vertex ? _vsTextures : _fsTextures;
	unsigned *highest = vertex ? &_vsHighestTexture : &_fsHighestTexture;
	[texture retain];
	[table[index] release];
	table[index] = texture;
	if (vertex) _vsTexDirty = YES;
	[(HakiosMetalTexture *)texture hakiosRefreshShadow];
	if (texture != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}
- (void)hakiosSetSampler:(id)sampler atIndex:(NSUInteger)index vertex:(BOOL)vertex
{
	const char *stage = vertex ? "vertex" : "fragment";
	if (index >= HM_MAX_SAMPLERS) {
		hm_print("refused: %s sampler index %lu is past Metal's table of %d\n", stage, (unsigned long)index, HM_MAX_SAMPLERS);
		snprintf(_refused, sizeof(_refused), "a %s sampler index past %d", stage, HM_MAX_SAMPLERS);
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[HakiosMetalSamplerState class]]) {
		hm_print("refused: the %s sampler at index %lu is a %s, not a sampler state of this device\n", stage, (unsigned long)index,
			 class_getName(object_getClass(sampler)));
		snprintf(_refused, sizeof(_refused), "the %s sampler at index %lu is not this device's", stage, (unsigned long)index);
		return;
	}
	HakiosMetalSamplerState **table = vertex ? _vsSamplers : _fsSamplers;
	unsigned *highest = vertex ? &_vsHighestSampler : &_fsHighestSampler;
	[sampler retain];
	[table[index] release];
	table[index] = sampler;
	if (vertex) _vsTexDirty = YES;
	if (sampler != nil && index + 1 > *highest) {
		*highest = (unsigned)index + 1;
	}
}
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index           { [self hakiosSetTexture:texture atIndex:index vertex:YES]; }
- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index         { [self hakiosSetTexture:texture atIndex:index vertex:NO]; }
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index      { [self hakiosSetSampler:sampler atIndex:index vertex:YES]; }
- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index    { [self hakiosSetSampler:sampler atIndex:index vertex:NO]; }

- (void)setVertexSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	(void)lodMinClamp; (void)lodMaxClamp;
	[self setVertexSamplerState:sampler atIndex:index];
}

- (void)setFragmentSamplerState:(id)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index
{
	(void)lodMinClamp; (void)lodMaxClamp;
	[self setFragmentSamplerState:sampler atIndex:index];
}

- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)setVertexSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	(void)lodMinClamps; (void)lodMaxClamps;
	[self setVertexSamplerStates:samplers withRange:range];
}

- (void)setFragmentSamplerStates:(const id *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range
{
	(void)lodMinClamps; (void)lodMaxClamps;
	[self setFragmentSamplerStates:samplers withRange:range];
}

/* The SPI that binds a texture and its sampler in one message (QuartzCore's image passes send it): the two public
 * setters, each with its own index, as the selector's words say */
- (void)setFragmentTexture:(id)texture atTextureIndex:(NSUInteger)textureIndex samplerState:(id)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}

- (void)setVertexTexture:(id)texture atTextureIndex:(NSUInteger)textureIndex samplerState:(id)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setVertexTexture:texture atIndex:textureIndex];
	[self setVertexSamplerState:sampler atIndex:samplerIndex];
}

/* --- rasterizer state: what step one fixes, said once when asked to change --- */

/* Culling and the front face: the pass struct's CULL_MODE and WINDING, which every draw after reads (hakios-metal's
 * GRAS_SU_CNTL; which winding FRONT_CW is was measured on the phone, probe 9cu) */
- (void)setCullMode:(MTLCullMode)cullMode
{
	_pass.cull_mode = (unsigned)cullMode;
}

- (void)setFrontFacingWinding:(MTLWinding)winding
{
	_frontFacingWinding = winding;
	_pass.winding = (unsigned)winding;
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
	if (fillMode != MTLTriangleFillModeFill) {
		hm_print("refused: triangle fill mode %lu (1 lines); VPC/PC_POLYGON_MODE are fixed at triangles in step one; the next draw is failed\n",
			 (unsigned long)fillMode);
		snprintf(_refused, sizeof(_refused), "triangle fill mode %lu is not served", (unsigned long)fillMode);
	}
}

/* Clip is Metal's default and what GRAS_CL_CNTL has (near and far clip enabled); clamping is a bit nothing sets yet */
- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
	if (mode != MTLDepthClipModeClip) {
		HM_ONCE("depth clip mode %lu (clamp) was set; step one clips, and without a depth attachment the difference is not visible\n",
			(unsigned long)mode);
	}
}

/* The depth test each later draw runs (nil: Metal's default, no test). A foreign object fails the next draw by name;
 * a test with no depth attachment is hakios-metal's refusal at the draw. */
- (void)setDepthStencilState:(id)state
{
	if (state == nil) {
		_pass.depth_state_set = 0;
		_pass.stencil_state_set = 0;
		return;
	}
	if (![state isKindOfClass:[HakiosMetalDepthStencilState class]]) {
		hm_print("refused: a depth/stencil state that is a %s, not one of this device's; the next draw is failed\n", class_getName(object_getClass(state)));
		snprintf(_refused, sizeof(_refused), "a depth/stencil state that is not this device's was bound");
		return;
	}
	_pass.depth_state_set = 1;
	_pass.depth_compare = [(HakiosMetalDepthStencilState *)state hakiosDepthCompare];
	_pass.depth_write = [(HakiosMetalDepthStencilState *)state hakiosDepthWrite] ? 1 : 0;
	/* Metal ignores the stencil half on a pass with no stencil attachment; so does this, rather than fail the draw */
	_pass.stencil_state_set = [(HakiosMetalDepthStencilState *)state hakiosStencil] && _pass.stencil != NULL;
	_pass.stencil_front = *[(HakiosMetalDepthStencilState *)state hakiosStencilFront];
	_pass.stencil_back = *[(HakiosMetalDepthStencilState *)state hakiosStencilBack];
}

/* the blend colour is the encoder's state each later draw reads (the BlendColor / BlendAlpha factors) */
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{
	_pass.blend_color[0] = red;
	_pass.blend_color[1] = green;
	_pass.blend_color[2] = blue;
	_pass.blend_color[3] = alpha;
}

/* inert given the fixed state, each said once: there is no depth and no stencil, so a depth bias or a stencil reference
 * changes nothing a draw here could show */

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	if (depthBias != 0.0f || slopeScale != 0.0f || clamp != 0.0f) {
		HM_ONCE("a depth bias (%g, slope %g, clamp %g) was set; there is no depth attachment, so it is not applied\n",
			(double)depthBias, (double)slopeScale, (double)clamp);
	}
}

/* the references each later draw compares against (Metal's are 32 bits; the plane is 8, and the test reads the low 8) */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_pass.stencil_front_reference = value & 0xff;
	_pass.stencil_back_reference = value & 0xff;
}

- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_pass.stencil_front_reference = front & 0xff;
	_pass.stencil_back_reference = back & 0xff;
}

/* the draws after this count into the pass's visibility result buffer at OFFSET (hakios-metal checks the mode, the
 * buffer and the offset at each draw, and refuses by name) */
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
	_pass.visibility_mode = (unsigned)mode;
	_pass.visibility_offset = offset;
}

- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)mappings
{
	(void)mappings;
	if (count > 1) {
		hm_print("refused: vertex amplification count %lu; profile 0 amplifies nothing; the next draw is failed\n", (unsigned long)count);
		snprintf(_refused, sizeof(_refused), "vertex amplification count %lu is not served", (unsigned long)count);
	}
}

/* --- store actions set during the pass (Metal allows them when the descriptor said Unknown) --- */

- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
	BOOL resolves = action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve;
	unsigned store;

	if (index >= 8 || (index == 0 ? _pass.color0 == NULL : _pass.more[index - 1].texture == NULL)) {
		hm_print("refused: a store action for colour attachment %lu, which this pass does not have; the next draw is failed\n", (unsigned long)index);
		snprintf(_refused, sizeof(_refused), "a store action for colour attachment %lu, which the pass does not have", (unsigned long)index);
		return;
	}
	if ((action != MTLStoreActionStore && action != MTLStoreActionDontCare && action != MTLStoreActionUnknown && !resolves) ||
	    (resolves && _resolveTo[index] == nil)) {
		hm_print("refused: colour store action %lu at %lu%s; Store, DontCare and a resolve into the pass's resolveTexture are served; the next "
			 "draw is failed\n", (unsigned long)action, (unsigned long)index, resolves ? " with no resolveTexture" : "");
		snprintf(_refused, sizeof(_refused), "colour store action %lu at %lu is not served", (unsigned long)action, (unsigned long)index);
		return;
	}
	_resolving[index] = resolves;
	store = action == MTLStoreActionMultisampleResolve ? (unsigned)MTLStoreActionDontCare
	      : action == MTLStoreActionStoreAndMultisampleResolve || action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
	if (index == 0) {
		_pass.store_action = store;
	} else {
		_pass.more[index - 1].store_action = store;
	}
}

- (void)setDepthStoreAction:(MTLStoreAction)action
{
	if (_pass.depth == NULL) {
		HM_ONCE("a depth store action (%lu) was set on a pass with no depth attachment; nothing to store\n", (unsigned long)action);
		return;
	}
	_pass.depth_store_action = action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
}

- (void)setStencilStoreAction:(MTLStoreAction)action
{
	if (_pass.stencil == NULL) {
		HM_ONCE("a stencil store action (%lu) was set on a pass with no stencil attachment; nothing to store\n", (unsigned long)action);
		return;
	}
	_pass.stencil_store_action = action == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)action;
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index
{
	HM_ONCE("colour store action options %#lx at index %lu; one sample here, no custom sample positions to keep\n", (unsigned long)options, (unsigned long)index);
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options
{
	HM_ONCE("depth store action options %#lx on a pass with no depth attachment\n", (unsigned long)options);
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options
{
	HM_ONCE("stencil store action options %#lx on a pass with no stencil attachment\n", (unsigned long)options);
}

/* --- the draws --- */

/*
 * One whole pass of hakios-metal's per call (begin, the state, the draw, the flushes that put the colour in memory): the
 * C interface's shape, chosen over a pass object because the private tree measured 41 us of fixed cost per draw and
 * nothing here yet draws more than once per pass. In sysmem mode Load and DontCare are the same thing (the RB writes the
 * memory as it draws, there is no tile to load into). A Clear belongs to the pass, not to each draw: the first draw
 * carries it (hakios-metal fills the attachment with the 2D engine before that draw), and once it is recorded the
 * stored action becomes Load, so a second draw does not wipe the first; an encoder that ends with the Clear unspent
 * records it alone at -endEncoding. hakios-metal judges the rest -- the program against the attachment's format, the primitive,
 * a zero vertex count, an instance count other than 1, a viewport or scissor outside the target, the buffer tables (step
 * one: empty) -- and refuses by name; the command buffer then ends in error with that sentence, printed here as well.
 */
- (void)hakiosDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self hakiosDraw:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:0];
}

/* the fragment constants each program was linked with, for the trace's lines (metal_trace, metal_skip) */
static NSMutableDictionary *hm_program_constants;

static void
hm_note_constants(const void *program, NSString *constants)
{
	@synchronized ([NSMutableDictionary class]) {
		if (hm_program_constants == nil) hm_program_constants = [[NSMutableDictionary alloc] init];
		[hm_program_constants setObject:constants forKey:[NSValue valueWithPointer:program]];
	}
}

static NSString *
hm_constants_of(const void *program)
{
	@synchronized ([NSMutableDictionary class]) {
		NSString *c = [hm_program_constants objectForKey:[NSValue valueWithPointer:program]];
		return c != nil ? c : @"";
	}
}

/* boot-arg metal_trace=1: each kind of draw said once -- its program, its target and the textures it samples -- so that
 * a wrong picture can be traced to the pass that made it. Off by default: a boot draws thousands. */
static BOOL
hm_tracing(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_trace=1") != NULL;
	}
	return on == 1;
}

/* boot-arg metal_skip=WORD (a diagnostic, beside metal_trace): a draw whose trace line holds WORD, its spaces written
 * as '_', is not drawn -- to find which kind of draw makes a part of the picture by taking it away */
static const char *
hm_skip_word(void)
{
	static char word[128];
	static int read;

	if (!read) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		read = 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_skip=")) != NULL) {
			at += strlen("metal_skip=");
			for (size_t i = 0; i + 1 < sizeof(word) && at[i] != '\0' && at[i] != ' '; i++) {
				word[i] = at[i] == '_' ? ' ' : at[i];
			}
		}
	}
	return word[0] != '\0' ? word : NULL;
}

/* boot-arg metal_kskip=LIST (a diagnostic, beside metal_skip; default empty, nothing skipped): a compute dispatch whose kernel's name is
 * in LIST, names separated by ',', encodes nothing (the pass is not run), to find which kernel makes an artifact by taking it away. A name
 * matches whole, or as a prefix when it ends in '*' (Kbd* skips every kernel whose name starts with Kbd). Each skipped kernel is said
 * once, with the process, on standard error. Unset, the cost of a dispatch is one test of a static. */
static BOOL
hm_kernel_skipped(const char *name)
{
	static char list[512];
	static int read;
	static char said[16][96];
	static unsigned nsaid;

	if (!read) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_kskip=")) != NULL) {
			at += strlen("metal_kskip=");
			for (size_t i = 0; i + 1 < sizeof(list) && at[i] != '\0' && at[i] != ' '; i++) {
				list[i] = at[i];
			}
		}
		read = 1;
	}
	if (list[0] == '\0' || name == NULL) {
		return NO;
	}
	for (const char *e = list; *e != '\0'; ) {
		const char *end = strchr(e, ',');
		const size_t n = end != NULL ? (size_t)(end - e) : strlen(e);
		BOOL hit = NO;

		if (n > 1 && e[n - 1] == '*') {
			hit = strncmp(name, e, n - 1) == 0;
		} else if (n > 0) {
			hit = strlen(name) == n && strncmp(name, e, n) == 0;
		}
		if (hit) {
			BOOL known = NO;

			for (unsigned i = 0; i < nsaid; i++) {
				if (strcmp(said[i], name) == 0) {
					known = YES;
				}
			}
			if (!known && nsaid < 16) {
				snprintf(said[nsaid++], sizeof(said[0]), "%s", name);
				hm_print("metal_kskip: kernel %s is not dispatched\n", name);
			}
			return YES;
		}
		e = end != NULL ? end + 1 : e + n;
	}
	return NO;
}

/* boot-arg metal_dump=cfg:NAME (a diagnostic): for draws whose program's name holds NAME, the first 128 bytes of each
 * fragment buffer, each content once (40 at most). An uber shader's loops run as many times as its configuration's bytes
 * say, so what one of its draws costs is in this buffer, not in its code */
static void
hm_dump_config(const char *program, hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count)
{
	static char name[64];
	static int state = -1;
	static NSMutableSet *seen;

	if (state < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		state = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=cfg:")) != NULL) {
			at += strlen("metal_dump=cfg:");
			for (size_t i = 0; i + 1 < sizeof(name) && at[i] != '\0' && at[i] != ' '; i++) name[i] = at[i];
			state = name[0] != '\0';
			seen = [[NSMutableSet alloc] init];
		}
	}
	if (state != 1 || program == NULL || strstr(program, name) == NULL || [seen count] >= 40) return;
	for (unsigned i = 0; i < count; i++) {
		if (buffers[i] == NULL) continue;
		const uint8_t *bytes = (const uint8_t *)hakios_metal_buffer_contents(buffers[i]);
		const uint64_t length = hakios_metal_buffer_length(buffers[i]);
		if (bytes == NULL || offsets[i] >= length) continue;
		const uint64_t n = length - offsets[i] < 128 ? length - offsets[i] : 128;
		char hex[2 * 128 + 1];
		for (uint64_t k = 0; k < n; k++) snprintf(hex + 2 * k, 3, "%02x", bytes[offsets[i] + k]);
		NSString *key = [NSString stringWithFormat:@"%u:%s", i, hex];
		if ([seen containsObject:key]) continue;
		[seen addObject:key];
		hm_print("cfg: %s fragment buffer %u (%llu bytes from %llu): %s\n", program, i, (unsigned long long)(length - offsets[i]),
			 (unsigned long long)offsets[i], hex);
	}
}

/*
 * YES for a draw of luma_boost, unless boot-arg metal_luma_boost=1. A library that has its own (an iOS 17
 * QuartzCore's, CA_QC_METALLIB off a Mac: the colour already drawn, by framebuffer fetch, through a LUT) gets it
 * drawn as a full-screen pass at 1.5 ms a draw, 83% of the GPU's timed passes (logs/224205-run.log,
 * metal_fps=draws); its stand-in there, inplace_copy, stores through texture 3 as an image, which a draw cannot
 * (logs/225648-run.log: backboardd aborted). The picture as it is -- what inplace_copy stands for -- is the draw
 * left out.
 */
static BOOL
hm_luma_boost_left_out(const char *program)
{
	static int keep = -1;

	if (program == NULL || strstr(program, "+luma_boost_l") == NULL) {
		return NO;
	}
	if (keep < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		keep = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_luma_boost=1") != NULL;
		HM_ONCE("luma_boost: %s (metal_luma_boost=1 draws it)\n", keep ? "drawn" : "left out, the picture as it is");
	}
	return !keep;
}

/* boot-arg metal_geom=SECONDS (a diagnostic): from SECONDS after the first draw on, 400 draws said with their vertices and
 * instances, and for CoreAnimation's path renderer the pixels each draw covers, read from its vertex buffers: path_blit's
 * rectangles (AxisAlignedRect at buffer 1) and path_rect's (PathRect at buffer 1, its clip-space padding in buffer 5) through the
 * matrix at buffer 2 -- what a draw of the pass costs is mostly how many pixels it covers, which its scissor does not say */
static void
hm_geom(const char *program, hakios_metal_buffer *const *vs, const uint64_t *offsets, unsigned count, unsigned vertices, unsigned instances,
	unsigned baseInstance, const struct hakios_metal_render_pass *pass)
{
	static int from = -2;
	static double start;
	static unsigned said;

	if (from == -2) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		from = -1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_geom=")) != NULL) {
			from = atoi(at + strlen("metal_geom="));
			start = hm_now();
		}
	}
	if (from < 0 || said >= 400 || hm_now() - start < from || program == NULL) return;
	said++;
	const double W = pass->color0 != NULL ? hakios_metal_texture_width(pass->color0) : 0;
	const double H = pass->color0 != NULL ? hakios_metal_texture_height(pass->color0) : 0;
	const float *m = NULL;
	if (count > 2 && vs[2] != NULL && hakios_metal_buffer_length(vs[2]) >= offsets[2] + 64) {
		m = (const float *)((const uint8_t *)hakios_metal_buffer_contents(vs[2]) + offsets[2]);
	}
	double pixels = 0;
	BOOL known = NO;
	const BOOL blitRects = strstr(program, "path_blit_vert") != NULL, pathRects = strstr(program, "path_rect_vert") != NULL;
	if (m != NULL && count > 1 && vs[1] != NULL && W > 0 && (blitRects || pathRects)) {
		const unsigned stride = blitRects ? 24 : 20;
		const uint8_t *at = (const uint8_t *)hakios_metal_buffer_contents(vs[1]) + offsets[1];
		const uint64_t room = hakios_metal_buffer_length(vs[1]) - offsets[1];
		float pad = 0;
		if (pathRects && count > 5 && vs[5] != NULL && hakios_metal_buffer_length(vs[5]) >= offsets[5] + 16) {
			pad = ((const float *)((const uint8_t *)hakios_metal_buffer_contents(vs[5]) + offsets[5]))[3];
		}
		known = YES;
		for (unsigned i = baseInstance; i < baseInstance + instances && (uint64_t)(i + 1) * stride <= room; i++) {
			const float *r = (const float *)(at + (size_t)i * stride);
			/* (path_rect's corners go through the matrix's diagonal alone; path_blit's through its first two columns) */
			const double x0 = r[0] * m[0] + r[1] * (blitRects ? m[4] : 0) + m[12], x1 = r[2] * m[0] + r[3] * (blitRects ? m[4] : 0) + m[12];
			const double y0 = r[0] * (blitRects ? m[1] : 0) + r[1] * m[5] + m[13], y1 = r[2] * (blitRects ? m[1] : 0) + r[3] * m[5] + m[13];
			double w = fabs(x1 - x0) * W / 2, h = (fabs(y1 - y0) + 2 * pad) * H / 2;   /* (the padding in clip space) */
			pixels += w * h;
		}
	}
	/* path_cubic: of its pieces, how many have a quad of any height on the target, and how many cubics have one */
	const unsigned shift = strstr(program, "path_cubic_vert_1") != NULL ? 3 : strstr(program, "path_cubic_vert_0") != NULL ? 1 : 0;
	if (shift != 0 && m != NULL && count > 1 && vs[1] != NULL && W > 0) {
		const uint64_t room = hakios_metal_buffer_length(vs[1]) - offsets[1];
		const float *c0 = (const float *)((const uint8_t *)hakios_metal_buffer_contents(vs[1]) + offsets[1]);
		unsigned live = 0, liveCubics = 0, lastCubic = ~0u;
		for (unsigned i = baseInstance; i < baseInstance + instances && (uint64_t)((i >> shift) + 1) * 40 <= room; i++) {
			const float *c = c0 + (size_t)(i >> shift) * 10;
			double ey[2];
			for (int k = 0; k < 2; k++) {
				const double t = (double)((i & ((1u << shift) - 1)) + k) / (1u << shift);
				const double x = ((c[2] * t + c[4]) * t + c[6]) * t + c[8], y = ((c[3] * t + c[5]) * t + c[7]) * t + c[9];
				ey[k] = (1 - (x * m[1] + y * m[5] + m[13])) * 0.5 * H;
			}
			const BOOL some = fabs(ey[1] - ey[0]) > 1e-3 && MAX(ey[0], ey[1]) > 0 && MIN(ey[0], ey[1]) < H;
			live += some;
			if (some && (i >> shift) != lastCubic) liveCubics++, lastCubic = i >> shift;
		}
		hm_print("geom: %s %u vertices x %u instances: %u pieces with height on the target, of %u cubics\n", program, vertices, instances, live, liveCubics);
		return;
	}
	if (known) {
		hm_print("geom: %s %u vertices x %u instances: %.0f pixels (%.2f screens)\n", program, vertices, instances, pixels, pixels / (W * H));
	} else {
		hm_print("geom: %s %u vertices x %u instances\n", program, vertices, instances);
	}
}

/* YES when the draw is to be left out (metal_skip); prints the kind once when tracing */
static BOOL
hm_trace_draw(const void *which, const char *program, const struct hakios_metal_render_pass *pass, hakios_metal_texture *const *textures, unsigned count,
	      unsigned primitive, unsigned blend)
{
	static NSMutableSet *seen;
	static unsigned printed;
	NSMutableString *line;
	const char *skip = hm_skip_word();
	BOOL skipped;

	if (!hm_tracing() && skip == NULL) {
		return NO;
	}
	line = [NSMutableString stringWithFormat:@"%s (%p fc%@) prim %u into %ux%u fmt %u load %u%s%s", program, which, hm_constants_of(which), primitive,
		pass->color0 != NULL ? hakios_metal_texture_width(pass->color0) : 0, pass->color0 != NULL ? hakios_metal_texture_height(pass->color0) : 0,
		pass->color0 != NULL ? hakios_metal_texture_format(pass->color0) : 0, pass->load_action,
		pass->color0 != NULL && hakios_metal_texture_iosurface(pass->color0) != 0 ? " (surface)" : "", blend ? " blend" : ""];
	for (unsigned i = 0; i < count; i++) {
		if (textures[i] == NULL) continue;
		[line appendFormat:@" t%u=%ux%u fmt %u%s", i, hakios_metal_texture_width(textures[i]), hakios_metal_texture_height(textures[i]),
			hakios_metal_texture_format(textures[i]), hakios_metal_texture_iosurface(textures[i]) != 0 ? " (surface)" : ""];
	}
	skipped = skip != NULL && strstr([line UTF8String], skip) != NULL;
	if (!hm_tracing() || printed >= 3000) {
		return skipped;
	}
	@synchronized ([NSMutableSet class]) {
		if (seen == nil) seen = [[NSMutableSet alloc] init];
		if ([seen containsObject:line]) return skipped;
		[seen addObject:line];
		printed++;
	}
	hm_print("trace: %s%s\n", [line UTF8String], skipped ? " (skipped)" : "");
	return skipped;
}

/* metal_rbtrace=1 (hm_rbtrace_on): a draw of RenderBox's glyph chain, each distinct one once (the first 96) -- primitive
 * (MTLPrimitiveType), vertex start+count, instances+base, indexed (index type +1, 0 none), cull and winding, the stencil
 * state (set; front and back: compare, stencil fail, depth fail, pass, read and write masks; references), the depth
 * attachment and test, each colour attachment (size, format, samples, levels, the level drawn, load, store, memoryless)
 * and each fragment texture (size, format, levels, samples, type) */
static void
hm_rbtrace_draw(const char *program, const struct hakios_metal_render_pass *pass, hakios_metal_texture *const *textures, unsigned count,
		unsigned primitive, unsigned start, unsigned vertices, unsigned instances, unsigned base, int indexed)
{
	static NSMutableSet *seen;
	const struct hakios_metal_stencil_face *f = &pass->stencil_front, *k = &pass->stencil_back;

	if (!hm_rbtrace_on() || !hm_rbtrace_chain(program)) return;
	NSMutableString *line = [NSMutableString stringWithFormat:@"rbtrace: draw %s prim %u v %u+%u i %u+%u idx %d cull %u wind %u st %d f %u,%u,%u,%u,%#x,%#x "
		"b %u,%u,%u,%u,%#x,%#x ref %u/%u; depth %s %ux%u f%u test %d cmp %u wr %d;", program, primitive, start, vertices, instances, base, indexed,
		pass->cull_mode, pass->winding, pass->stencil_state_set, f->compare, f->stencil_fail, f->depth_fail, f->pass, f->read_mask, f->write_mask,
		k->compare, k->stencil_fail, k->depth_fail, k->pass, k->read_mask, k->write_mask, pass->stencil_front_reference,
		pass->stencil_back_reference, pass->depth != NULL ? "yes" : "no", pass->depth != NULL ? hakios_metal_texture_width(pass->depth) : 0,
		pass->depth != NULL ? hakios_metal_texture_height(pass->depth) : 0, pass->depth != NULL ? hakios_metal_texture_format(pass->depth) : 0,
		pass->depth_state_set, pass->depth_compare, pass->depth_write];
	for (unsigned i = 0; i < 8; i++) {
		hakios_metal_texture *t = i == 0 ? pass->color0 : pass->more[i - 1].texture;

		if (t == NULL) continue;
		[line appendFormat:@" [c%u %ux%u f%u s%u lv%u at%u ld%u st%u%s]", i, hakios_metal_texture_width(t), hakios_metal_texture_height(t),
			hakios_metal_texture_format(t), hakios_metal_texture_samples(t), hakios_metal_texture_levels(t),
			i == 0 ? pass->color0_level : pass->more[i - 1].level, i == 0 ? pass->load_action : pass->more[i - 1].load_action,
			i == 0 ? pass->store_action : pass->more[i - 1].store_action, hakios_metal_texture_is_memoryless(t) ? " ML" : ""];
	}
	for (unsigned i = 0; i < count; i++) {
		if (textures[i] == NULL) continue;
		[line appendFormat:@" t%u=%ux%u f%u lv%u s%u ty%u", i, hakios_metal_texture_width(textures[i]), hakios_metal_texture_height(textures[i]),
			hakios_metal_texture_format(textures[i]), hakios_metal_texture_levels(textures[i]), hakios_metal_texture_samples(textures[i]),
			hakios_metal_texture_type(textures[i])];
	}
	@synchronized ([NSMutableSet class]) {
		if (seen == nil) seen = [[NSMutableSet alloc] init];
		if ([seen count] >= 96 || [seen containsObject:line]) return;
		[seen addObject:line];
	}
	hm_print("%s\n", [line UTF8String]);
}

/* the draws in one: INDEX_BUFFER non-nil is an indexed draw (COUNT its indices, START unread); timed for metal_fps */
- (void)hakiosDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
       indexBuffer:(id)indexBuffer indexType:(MTLIndexType)indexType indexOffset:(NSUInteger)indexOffset baseVertex:(NSInteger)baseVertex
      baseInstance:(NSUInteger)baseInstance
{
	const double began = hm_fps_on() ? hm_now() : 0;
	uint64_t tpidr = 0;

	if (began != 0) __asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(tpidr));   /* (the processor number: set_thread_registers, cswitch.s) */
	if (began != 0 && hm_sampling()) {
		static dispatch_once_t once;
		dispatch_once(&once, ^{
			pthread_t th;
			pthread_create(&th, NULL, hm_sampler, NULL);
		});
		hm_sample_thread = mach_thread_self();
	}
	[self hakiosDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:indexBuffer indexType:indexType
		 indexOffset:indexOffset baseVertex:baseVertex baseInstance:baseInstance];
	if (began != 0 && hm_sampling()) {
		const mach_port_t me = hm_sample_thread;
		hm_sample_thread = 0;
		mach_port_deallocate(mach_task_self(), me);
	}
	if (began != 0) hm_fps_drew(hm_now() - began, (unsigned)(tpidr & 0xfff));
	if (began != 0) hm_fps.lastTpidr = tpidr;
}

/* A draw of CoreAnimation's path renderer, or one that writes its mask, against the map (ca_paths.h): YES when it has
 * been drawn here (path_blit and path_clear, cut to the map, or not at all), NO when it is to be drawn as it is (the map
 * brought up to date with it first) */
- (BOOL)hakiosPathDraw:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	const unsigned role = [_pipeline hakiosPathRole];
	const struct ca_paths_viewport vp = _hasViewport ? (struct ca_paths_viewport){_viewport.x, _viewport.y, _viewport.width, _viewport.height}
						      : (struct ca_paths_viewport){0, 0, _mask.width, _mask.height};
	hakios_metal_buffer *vs[HM_MAX_BUFFERS];

	for (unsigned i = 0; i < _vsHighest; i++) {
		vs[i] = _vsBuffers[i] != nil ? [_vsBuffers[i] hakiosBuffer] : NULL;
	}
	if (role == CA_PATH_NONE) {
		if ([_pipeline hakiosColorWrites] >> CA_PATHS_MASK & 1) {
			ca_paths_fill(&_mask);
			hm_paths_stat.fills++;
			strlcpy(hm_paths_stat.fillBy, hakios_metal_program_name([_pipeline hakiosProgram]), sizeof(hm_paths_stat.fillBy));
		}
		return NO;
	}
	/* (metal_gmem_off's 2048, a measurement: the path renderer's draws left out, to time the pass without them) */
	if ((hm_gmem_off() & 2048) != 0) {
		return YES;
	}
	const float *m = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 2, 64);
	if (role == CA_PATH_RECT || role == CA_PATH_CUBIC) {
		const uint8_t *edges = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 1, 1);
		const uint64_t room = edges != NULL ? hakios_metal_buffer_length(vs[1]) - _vsOffsets[1] : 0;

		if (!ca_paths_cover(&_mask, (enum ca_path_role)role, [_pipeline hakiosPathShift], &vp, m, hm_vs_bytes(vs, _vsOffsets, _vsHighest, 5, 16),
				    edges, room, (unsigned)instances, (unsigned)baseInstance)) {
			ca_paths_fill(&_mask);
			hm_paths_stat.fills++;
			strlcpy(hm_paths_stat.fillBy, "(edges it could not read)", sizeof(hm_paths_stat.fillBy));
		}
		return NO;
	}
	/* path_blit, path_clear: four vertices a rectangle (buffer 1), through the matrix at buffer 2 */
	const uint8_t *rects = hm_vs_bytes(vs, _vsOffsets, _vsHighest, 1, (uint64_t)(baseInstance + instances) * 24);
	if (m == NULL || rects == NULL || count != 4 || primitive != MTLPrimitiveTypeTriangleStrip || start != 0) {
		return NO;
	}
	rects += (size_t)baseInstance * 24;
	uint8_t *cut = malloc(HM_MASK_CUT_MAX * 24);
	const int n = cut != NULL && [_pipeline hakiosPathKeepsOnZero] ? ca_paths_cut(&_mask, &vp, m, rects, (unsigned)instances, cut, HM_MASK_CUT_MAX) : -1;
	_inPathDraw = YES;
	hm_paths_stat.cut += n > 0, hm_paths_stat.rects += n > 0 ? (unsigned)n : 0, hm_paths_stat.left += n == 0, hm_paths_stat.asIs += n < 0;
	if (n > 0) {
		HakiosMetalBuffer *old = [_vsBuffers[1] retain];
		const uint64_t oldOffset = _vsOffsets[1];

		[self setVertexBytes:cut length:(NSUInteger)n * 24 atIndex:1];
		[self hakiosDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:(NSUInteger)n indexBuffer:nil indexType:MTLIndexTypeUInt16
			 indexOffset:0 baseVertex:0 baseInstance:0];
		[self setVertexBuffer:old offset:oldOffset atIndex:1];
		[old release];
	} else if (n < 0) {
		[self hakiosDrawOnce:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
			 indexOffset:0 baseVertex:0 baseInstance:baseInstance];
	}
	/* (n 0: the mask is 0 under every rectangle, so the draw would change nothing) */
	_inPathDraw = NO;
	free(cut);
	if ([_pipeline hakiosPathZeroes]) {
		const unsigned scissor[4] = {_scissor.x, _scissor.y, _scissor.width, _scissor.height};
		unsigned before = 0, after = 0;
		for (unsigned b = 0; b < _mask.bands; b++) before += _mask.hi[b] > _mask.lo[b];
		ca_paths_zeroed(&_mask, &vp, m, rects, (unsigned)instances, _hasScissor ? scissor : NULL);
		for (unsigned b = 0; b < _mask.bands; b++) after += _mask.hi[b] > _mask.lo[b];
		/* (once or twice: a draw that wrote 0 and emptied no band of the map -- its rectangles, as the map read them) */
		static unsigned told;
		if (before != 0 && after == before && told < 2) {
			told++;
			NSMutableString *line = [NSMutableString string];
			for (unsigned i = 0; i < instances && i < 16; i++) {
				const float *r = (const float *)(rects + (size_t)i * 24);
				[line appendFormat:@" (%.4f,%.4f)-(%.4f,%.4f)", vp.x + (r[0] * m[0] + m[12] + 1) * 0.5 * vp.w, vp.y + (1 - (r[1] * m[5] + m[13])) * 0.5 * vp.h,
					vp.x + (r[2] * m[0] + m[12] + 1) * 0.5 * vp.w, vp.y + (1 - (r[3] * m[5] + m[13])) * 0.5 * vp.h];
			}
			hm_print("paths: %s wrote 0 and emptied none of %u bands; viewport %g,%g %gx%g, scissor %s %u,%u %ux%u; its %lu rectangles:%s\n",
				 role == CA_PATH_BLIT ? "path_blit" : "path_clear", before, vp.x, vp.y, vp.w, vp.h, _hasScissor ? "set" : "none", _scissor.x,
				 _scissor.y, _scissor.width, _scissor.height, (unsigned long)instances, [line UTF8String]);
		}
	}
	return YES;
}

- (void)hakiosDrawOnce:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
	   indexBuffer:(id)indexBuffer indexType:(MTLIndexType)indexType indexOffset:(NSUInteger)indexOffset baseVertex:(NSInteger)baseVertex
	  baseInstance:(NSUInteger)baseInstance
{
	const BOOL dt = hm_draw_timers() && hm_fps_on();   /* (only the windows that report them count: the draws they divide by are the window's) */
	uint64_t dtLast = dt ? mach_absolute_time() : 0;

	if (_mask.bands != 0 && !_inPathDraw && _pipeline != nil && indexBuffer == nil && _indirectArgs == nil && _refused[0] == '\0' &&
	    [self hakiosPathDraw:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:baseInstance]) {
		return;
	}
	if (_indirectArgs == nil && _pass.visibility_mode == 0 && hm_skip_empty_on()) {
		/* (a viewport of exactly zero width or height only: a negative or NaN one is not judged here, it goes to the core as before --
		 * a flipped viewport must never be taken for an empty one) */
		BOOL empty = count == 0 || instances == 0 || (_hasViewport && (_viewport.width == 0 || _viewport.height == 0));

		if (!empty && _hasScissor) {
			const uint64_t tw = _pass.color0 != NULL ? hakios_metal_texture_width(_pass.color0) : 0;
			const uint64_t th = _pass.color0 != NULL ? hakios_metal_texture_height(_pass.color0) : 0;

			empty = _scissor.width == 0 || _scissor.height == 0 || (tw != 0 && (uint64_t)_scissor.x >= tw) || (th != 0 && (uint64_t)_scissor.y >= th);
		}
		if (empty) {
			__atomic_fetch_add(&hm_empty_left_out, 1, __ATOMIC_RELAXED);
			return;
		}
	}
	hakios_metal_cb *cb = [self hakiosCb];
	int drawn;
	hakios_metal_buffer *vs[HM_MAX_BUFFERS], *fs[HM_MAX_BUFFERS];
	/* an indirect draw's buffer, taken here so that no return below leaves it for the next draw */
	id indirectArgs = _indirectArgs;
	NSUInteger indirectOffset = _indirectOffset;
	_indirectArgs = nil;
	hakios_metal_texture *fsTex[HM_MAX_TEXTURES], *vsTex[HM_MAX_TEXTURES];
	hakios_metal_sampler *fsSamp[HM_MAX_SAMPLERS], *vsSamp[HM_MAX_SAMPLERS];

	if (_pipeline == nil) {
		hm_print("refused: a draw with no render pipeline state; the command buffer is failed\n");
		hakios_metal_cb_refuse(cb, "a draw with no render pipeline state");
		return;
	}
	if (_refused[0] != '\0') {
		hm_print("refused: this draw, because %s; the command buffer is failed\n", _refused);
		hakios_metal_cb_refuse(cb, _refused);
		return;
	}
	if (dt) hm_dt_add(&dtLast, hm_dt_entry);
	for (unsigned i = 0; i < _vsHighest; i++) {
		vs[i] = _vsBuffers[i] != nil ? [_vsBuffers[i] hakiosBuffer] : NULL;
	}
	for (unsigned i = 0; i < _fsHighest; i++) {
		fs[i] = _fsBuffers[i] != nil ? [_fsBuffers[i] hakiosBuffer] : NULL;
	}
	for (unsigned i = 0; i < _fsHighestTexture; i++) {
		fsTex[i] = _fsTextures[i] != nil ? [_fsTextures[i] hakiosTexture] : NULL;
		if (_fsTextures[i] != nil && hm_timeline_on()) {
			unsigned kind = [_fsTextures[i] hakiosStorageKind];
			const unsigned origin = hakios_metal_texture_origin([_fsTextures[i] hakiosTexture]);
			if (origin == 2) kind = 2;   /* (over a buffer's rows: counted where managed was, which iOS has not) */
			if (origin == 3) kind = 5;   /* (compressed) */
			const double bytes = 4.0 * [_fsTextures[i] width] * [_fsTextures[i] height];
			if (kind < 6 && bytes >= 65536) {
				pthread_mutex_lock(&hm_fps.lock);
				hm_fps.sampledBytes[kind] += bytes;
				/* ...and by size and origin, the 16 first kinds seen */
				const unsigned w = (unsigned)[_fsTextures[i] width], h = (unsigned)[_fsTextures[i] height];
				unsigned k = 0;
				while (k < 16 && hm_fps.bySize[k].bytes != 0 && !(hm_fps.bySize[k].w == w && hm_fps.bySize[k].h == h && hm_fps.bySize[k].origin == origin)) k++;
				if (k < 16) {
					hm_fps.bySize[k].w = w, hm_fps.bySize[k].h = h, hm_fps.bySize[k].origin = origin;
					hm_fps.bySize[k].bytes += bytes;
				}
				pthread_mutex_unlock(&hm_fps.lock);
			}
		}
	}
	for (unsigned i = 0; i < _fsHighestSampler; i++) {
		fsSamp[i] = _fsSamplers[i] != nil ? [_fsSamplers[i] hakiosSampler] : NULL;
	}
	for (unsigned i = 0; i < _vsHighestTexture; i++) {
		vsTex[i] = _vsTextures[i] != nil ? [_vsTextures[i] hakiosTexture] : NULL;
	}
	for (unsigned i = 0; i < _vsHighestSampler; i++) {
		vsSamp[i] = _vsSamplers[i] != nil ? [_vsSamplers[i] hakiosSampler] : NULL;
	}
	if (_vsTexDirty || _vsHighestTexture != 0 || _vsHighestSampler != 0) {
		hakios_metal_cb_set_vertex_textures(cb, vsTex, _vsHighestTexture, vsSamp, _vsHighestSampler);
		_vsTexDirty = NO;
	}
	if (dt) hm_dt_add(&dtLast, hm_dt_bind);
	hakios_metal_program *program = [_pipeline hakiosProgramFor:fs offsets:_fsOffsets count:_fsHighest];

	if ([_pipeline hakiosCanSpecialise]) {
		/* (an uber shader's draw: with the program compiled for what its buffer holds, or the uber shader's own while that compiles) */
		if (program != [_pipeline hakiosProgram]) __atomic_fetch_add(&hm_spec_used, 1, __ATOMIC_RELAXED);
		else __atomic_fetch_add(&hm_spec_fallback, 1, __ATOMIC_RELAXED);
	}

	if (dt) hm_dt_add(&dtLast, hm_dt_key);
	hm_dump_config(hakios_metal_program_name(program), fs, _fsOffsets, _fsHighest);
	hm_geom(hakios_metal_program_name(program), vs, _vsOffsets, _vsHighest, (unsigned)count, (unsigned)instances, (unsigned)baseInstance, &_pass);
	hm_rbtrace_draw(hakios_metal_program_name([_pipeline hakiosProgram]), &_pass, fsTex, _fsHighestTexture, (unsigned)primitive, (unsigned)start,
			(unsigned)count, (unsigned)instances, (unsigned)baseInstance, indexBuffer != nil ? (int)indexType + 1 : 0);
	if (hm_gd_budget() != 0) {
		unsigned bits = hm_gd_chain_bits(hakios_metal_program_name([_pipeline hakiosProgram]));

		/* (uber_ counts only for a draw that samples a BGR10A2 (94) texture, the primitive_image output: RenderBox draws most of
		 * SpringBoard with it, and those passes would fill the HM_GD_PASSES of a claimed buffer before the glyph's composite) */
		if (bits & 0x80u) {
			unsigned f94 = 0;

			for (unsigned i = 0; i < _fsHighestTexture && !f94; i++) f94 = fsTex[i] != NULL && hakios_metal_texture_format(fsTex[i]) == 94;
			if (!f94) bits &= ~0x80u;
		}
		_glyphProgs |= bits;
	}
	if (hm_sd_budget() == HM_SD_CHAIN && _fsTextures[4] != nil) hm_sd3_glass(hakios_metal_program_name([_pipeline hakiosProgram]), fsTex[4]);
	if (hm_sd_budget() == HM_SD_CHAIN && _sub == NULL &&
	    ((_pass.color0 != NULL && (void *)_pass.color0 == atomic_load(&hm_sd3_sdf)) || hm_sd3_candidate(hakios_metal_program_name([_pipeline hakiosProgram])))) {
		/* (sdfdump 3: a candidate draw, or any draw into the glass's SDF texture; the pass is claimed by its first one: a pass
		 * into the SDF texture always (HM_SD3_WRITES of them), another one when its buffer owns the record) */
		if (_sd3.serial == 0 && _sd3.matched == 0) {
			if (_pass.color0 != NULL && (void *)_pass.color0 == atomic_load(&hm_sd3_sdf)) {
				struct hakios_metal_scissor sc = {0, 0, 0, 0};

				if (_hasScissor) sc = _scissor;
				_sd3.serial = hm_sd3_claim_sdf(hakios_metal_program_name([_pipeline hakiosProgram]), hakios_metal_texture_width(_pass.color0),
							       hakios_metal_texture_height(_pass.color0), &sc);
			} else {
				_sd3.serial = hm_sd3_claim(cb);
			}
		}
		if (_sd3.serial != 0) {
			if (_sd3.matched == 0) {   /* (the first candidate's input: an SDF producer's fragment texture 3, read back at the pass's end) */
				[_sd3Input release];
				_sd3Input = [_fsTextures[3] retain];
			}
			const uint8_t *fc = NULL;
			uint64_t fl = 0;

			if (_fsBuffers[0] != nil && [_fsBuffers[0] contents] != NULL && [_fsBuffers[0] length] > _fsOffsets[0]) {
				fc = (const uint8_t *)[_fsBuffers[0] contents] + _fsOffsets[0];
				fl = [_fsBuffers[0] length] - _fsOffsets[0];
			}
			hm_sd3_note(&_sd3, hakios_metal_program_name([_pipeline hakiosProgram]), &_viewport, &_scissor, (unsigned)primitive, (unsigned)count,
				    (unsigned)instances, fsTex, _fsHighestTexture, fc, fl);
		}
	}
	if (hm_sd_budget() != 0 && hm_sd_budget() != HM_SD_CHAIN && _sdfSerial == 0 && _sub == NULL && _fsTextures[4] != nil && atomic_load(&hm_sd_claimed) < hm_sd_budget()) {
		const char *name = hakios_metal_program_name([_pipeline hakiosProgram]);

		/* (a glass_background_* draw that samples the SDF image as fragment texture 4; the analytic _sdf_ variants have none) */
		if (name != NULL && strstr(name, "glass_background_") != NULL && strstr(name, "_sdf_") == NULL && (_sdfSerial = hm_sd_claim()) != 0) {
			_sdfTexture = [_fsTextures[4] retain];
		}
	}
	if (hm_trace_draw([_pipeline hakiosProgram], hakios_metal_program_name([_pipeline hakiosProgram]), &_pass, fsTex, _fsHighestTexture, (unsigned)primitive, 0)) {
		return;
	}
	if (hm_luma_boost_left_out(hakios_metal_program_name([_pipeline hakiosProgram]))) {
		return;
	}
	if (indexBuffer != nil && ![indexBuffer isKindOfClass:[HakiosMetalBuffer class]]) {
		hm_print("refused: an indexed draw from a %s, not a buffer of this device; the command buffer is failed\n", class_getName(object_getClass(indexBuffer)));
		hakios_metal_cb_refuse(cb, "an indexed draw from a buffer that is not this device's");
		return;
	}
	/* a word this encoder has not counted into yet starts from zero: Metal's result is the pass's count */
	if (_pass.visibility_mode != 0) {
		if (_visibilityCounted == nil) _visibilityCounted = [[NSMutableIndexSet alloc] init];
		_pass.visibility_reset = ![_visibilityCounted containsIndex:(NSUInteger)(_pass.visibility_offset / 8)];
	}
	if (indirectArgs != nil) {
		if (![indirectArgs isKindOfClass:[HakiosMetalBuffer class]]) {
			hm_print("refused: an indirect draw whose arguments are in a %s, not a buffer of this device; the command buffer is failed\n",
				 class_getName(object_getClass(indirectArgs)));
			hakios_metal_cb_refuse(cb, "an indirect draw's arguments in a buffer that is not this device's");
			return;
		}
		hakios_metal_cb_set_indirect(cb, [(HakiosMetalBuffer *)indirectArgs hakiosBuffer], (uint64_t)indirectOffset);
	}
	const double coreBegan = hm_fps_on() ? hm_now() : 0;
	if (indexBuffer != nil) {
		drawn = hakios_metal_cb_draw_indexed(cb, program, &_pass, _hasViewport ? &_viewport : NULL, _hasScissor ? &_scissor : NULL,
						     (unsigned)primitive, (unsigned)count, (unsigned)indexType, [(HakiosMetalBuffer *)indexBuffer hakiosBuffer],
						     (uint64_t)indexOffset, (unsigned)instances, (int)baseVertex, (unsigned)baseInstance, vs, _vsOffsets, _vsHighest, fs,
						     _fsOffsets, _fsHighest, fsTex, _fsHighestTexture, fsSamp, _fsHighestSampler);
	} else {
		drawn = hakios_metal_cb_draw3(cb, program, &_pass, _hasViewport ? &_viewport : NULL, _hasScissor ? &_scissor : NULL,
					      (unsigned)primitive, (unsigned)start, (unsigned)count, (unsigned)instances, (unsigned)baseInstance,
					      vs, _vsOffsets, _vsHighest, fs, _fsOffsets, _fsHighest, fsTex, _fsHighestTexture, fsSamp, _fsHighestSampler);
	}
	if (coreBegan != 0) hm_fps_core(hm_now() - coreBegan);
	if (drawn == 0 && _pass.visibility_mode != 0) {
		[_visibilityCounted addIndex:(NSUInteger)(_pass.visibility_offset / 8)];
	}
	if (drawn != 0) {
		hm_print("refused: a draw of %s, primitive %lu, %lu vertices from %lu, %lu instance(s), load %u store %u, %u vertex and %u fragment "
			 "buffer slots: %s\n", hakios_metal_program_name([_pipeline hakiosProgram]), (unsigned long)primitive, (unsigned long)count,
			 (unsigned long)start, (unsigned long)instances, _pass.load_action, _pass.store_action, _vsHighest, _fsHighest, hakios_metal_error());
		hakios_metal_cb_refuse(cb, hakios_metal_error());
		return;
	}
	hm_spend_clears(&_pass);   /* the fills are recorded: the pass's later draws load what they left */
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
	[self hakiosDraw:primitive vertexStart:start vertexCount:count instanceCount:1];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self hakiosDraw:primitive vertexStart:start vertexCount:count instanceCount:instances];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)baseInstance
{
	[self hakiosDraw:primitive vertexStart:start vertexCount:count instanceCount:instances indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:baseInstance];
}

/* Indirect, patch and mesh draws: each is refused by name AND fails the command buffer at once, because a draw that
 * vanishes without a word is the worst outcome available (the compute encoder's indirect dispatch rule). Indirect ones
 * need a grid read by the GPU, patches the tessellation stages (HS/DS off here), mesh draws the object/mesh stages. */
- (void)hakiosRefuseDraw:(SEL)sel what:(const char *)what
{
	hm_refusal(self, sel, what);
	hakios_metal_cb_refuse([self hakiosCb], "a draw of a kind that is not served (indexed, indirect, patches or mesh)");
}

/* Indexed draws: hakios-metal's 7-word CP_DRAW_INDX_OFFSET with Metal's primitive restart; it refuses by name what it
 * does not serve (a negative base vertex, an offset that is not a multiple of the index size) */
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		hakios_metal_cb_refuse([self hakiosCb], "an indexed draw with no index buffer");
		return;
	}
	[self hakiosDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:1 indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instances
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		hakios_metal_cb_refuse([self hakiosCb], "an indexed draw with no index buffer");
		return;
	}
	[self hakiosDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:instances indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
	if (indexBuffer == nil) {
		hm_print("refused: an indexed draw with no index buffer; the command buffer is failed\n");
		hakios_metal_cb_refuse([self hakiosCb], "an indexed draw with no index buffer");
		return;
	}
	[self hakiosDraw:primitive vertexStart:0 vertexCount:indexCount instanceCount:instances indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:baseVertex baseInstance:baseInstance];
}

/* Indirect draws: the counts, starts and bases are read by the GPU as it runs the draw (CP_DRAW_INDIRECT_MULTI), so
 * the counts handed on here are placeholders the core does not read */
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexType:(MTLIndexType)indexType indexBuffer:(id)indexBuffer
	    indexBufferOffset:(NSUInteger)indexBufferOffset indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	if (indexBuffer == nil || indirectBuffer == nil) {
		hm_print("refused: an indirect indexed draw with no %s; the command buffer is failed\n", indexBuffer == nil ? "index buffer" : "argument buffer");
		hakios_metal_cb_refuse([self hakiosCb], "an indirect indexed draw with a buffer missing");
		return;
	}
	_indirectArgs = indirectBuffer;
	_indirectOffset = indirectBufferOffset;
	[self hakiosDraw:primitive vertexStart:0 vertexCount:1 instanceCount:1 indexBuffer:indexBuffer indexType:indexType
	     indexOffset:indexBufferOffset baseVertex:0 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitive indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	if (indirectBuffer == nil) {
		hm_print("refused: an indirect draw with no argument buffer; the command buffer is failed\n");
		hakios_metal_cb_refuse([self hakiosCb], "an indirect draw with no argument buffer");
		return;
	}
	_indirectArgs = indirectBuffer;
	_indirectOffset = indirectBufferOffset;
	[self hakiosDraw:primitive vertexStart:0 vertexCount:1 instanceCount:1 indexBuffer:nil indexType:MTLIndexTypeUInt16
	     indexOffset:0 baseVertex:0 baseInstance:0];
}

- (void)drawPatches:(NSUInteger)patches patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id)patchIndexBuffer
     patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	(void)patches; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)instances; (void)baseInstance;
	[self hakiosRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawPatches:(NSUInteger)patches patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
     indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)patches; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset;
	[self hakiosRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawIndexedPatches:(NSUInteger)patches patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id)controlPointIndexBuffer
 controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
	(void)patches; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer;
	(void)controlPointIndexBufferOffset; (void)instances; (void)baseInstance;
	[self hakiosRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

- (void)drawIndexedPatches:(NSUInteger)patches patchIndexBuffer:(id)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
	    indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)patches; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset;
	(void)indirectBuffer; (void)indirectBufferOffset;
	[self hakiosRefuseDraw:_cmd what:"has no tessellation stages (HS and DS are off); the command buffer is failed"];
}

/* the mesh draws are REAL in _MTLCommandEncoder (they re-send themselves), so they are overridden rather than left to
 * reach code written for Apple's mesh encoder */
- (void)drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)groups; (void)objectThreads; (void)meshThreads;
	[self hakiosRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)threads; (void)objectThreads; (void)meshThreads;
	[self hakiosRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
		   threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
	(void)indirectBuffer; (void)indirectBufferOffset; (void)objectThreads; (void)meshThreads;
	[self hakiosRefuseDraw:_cmd what:"has no mesh or object stages; the command buffer is failed"];
}

- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range
{
	(void)icb; (void)range;
	[self hakiosRefuseDraw:_cmd what:"has no indirect command buffers (the GPU reads no draw arguments here); the command buffer is failed"];
}

- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
{
	(void)icb; (void)indirectBuffer; (void)indirectBufferOffset;
	[self hakiosRefuseDraw:_cmd what:"has no indirect command buffers (the GPU reads no draw arguments here); the command buffer is failed"];
}

/*
 * Served by construction, as in the compute encoder: each draw here is a whole pass whose tail flushes the CCU and the
 * caches (PC_CCU_FLUSH_COLOR_TS, CACHE_FLUSH_TS) and whose head invalidates them, one queue runs its command buffers
 * in commit order, and every allocation is resident for its whole life. A barrier, a fence or a residency request asks
 * for an ordering that is already the only one there is.
 */
- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages  { (void)fence; (void)stages; }
- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)resource; (void)usage; (void)stages; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
	(void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeap:(id)heap stages:(MTLRenderStages)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages { (void)heaps; (void)count; (void)stages; }

/* abstract in _MTLCommandEncoder (inheriting it aborts); a packing hint the compiler decides for itself here */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

/* The tile an Apple GPU's imageblock covers, which the protocol lets a client read at any time. This GPU draws straight
 * into memory and has no tile here; the honest number is 0, and a READER is not a binding -- left to the catch-all it
 * would fail the next draw, which only a dropped input deserves -- so both are answered here, with a line once. */
- (NSUInteger)tileWidth
{
	HM_ONCE("a render encoder's tile width or height was asked for; this GPU draws in sysmem with no tile memory, and 0 is answered\n");
	return 0;
}

- (NSUInteger)tileHeight
{
	HM_ONCE("a render encoder's tile width or height was asked for; this GPU draws in sysmem with no tile memory, and 0 is answered\n");
	return 0;
}

/* tile shading (setTileBytes:, dispatchThreadsPerTile:, setThreadgroupMemoryLength:offset:atIndex:), function tables,
 * tessellation factor buffers, counter sampling and the object/mesh setters are declared by <MTLRenderCommandEncoder>
 * and refused through -forwardInvocation: (or Metal's own abstract bodies) above, by name */

- (void)endEncoding
{
	/* a Clear no draw spent: the pass still owes it (a pass that only clears is how many clients wipe a drawable) */
	/* (not on a command buffer a refused draw already failed -- it holds an error before commit: its first sentence is the one that matters) */
	if (hm_owes_clear(&_pass) && hakios_metal_cb_error([self hakiosCb])[0] == '\0' &&
	    hakios_metal_cb_clear([self hakiosCb], &_pass) != 0) {
		hm_print("refused: a pass that only clears: %s\n", hakios_metal_error());
		hakios_metal_cb_refuse([self hakiosCb], hakios_metal_error());
	}
	hm_spend_clears(&_pass);
	/* the resolves: each multisample attachment's samples into its resolveTexture, pixel for pixel. With metal_msaa the open pass
	 * takes them (hakios_metal_cb_resolve) and its tiles resolve as they store where the event blit can, the 2D engine after the
	 * pass where not; otherwise the 2D engine's blit, which closes the pass first so that it reads what the draws wrote */
	for (unsigned i = 0; i < 8; i++) {
		if (!_resolving[i] || hakios_metal_cb_error([self hakiosCb])[0] != '\0') {
			continue;
		}
		if (hm_msaa_max() > 1 && _resolveLevel[i] == 0) {
			if (hakios_metal_cb_resolve([self hakiosCb], [_resolveFrom[i] hakiosTexture], [_resolveTo[i] hakiosTexture], _resolveLevel[i]) != 0) {
				hm_print("refused: the resolve of colour attachment %u: %s\n", i, hakios_metal_error());
				hakios_metal_cb_refuse([self hakiosCb], hakios_metal_error());
			}
			continue;
		}
		if (hakios_metal_cb_blit([self hakiosCb], [_resolveFrom[i] hakiosTexture], 0, 0, 0, (unsigned)[_resolveFrom[i] width],
					 (unsigned)[_resolveFrom[i] height], [_resolveTo[i] hakiosTexture], _resolveLevel[i], 0, 0,
					 (unsigned)[_resolveFrom[i] width], (unsigned)[_resolveFrom[i] height], 0) != 0) {
			hm_print("refused: the resolve of colour attachment %u: %s\n", i, hakios_metal_error());
			hakios_metal_cb_refuse([self hakiosCb], hakios_metal_error());
		}
	}
	if (_glyphProgs != 0 && _sub == NULL) {
		/* (a multisample attachment (metal_msaa) is not readable: its resolveTexture, resolved above, is copied in its place) */
		struct hakios_metal_render_pass shown = _pass;

		for (unsigned i = 0; i < 8; i++) {
			hakios_metal_texture *t = i == 0 ? shown.color0 : shown.more[i - 1].texture;

			if (t == NULL || !_resolving[i] || _resolveTo[i] == nil || hakios_metal_texture_type(t) == 2) continue;
			if (i == 0) shown.color0 = [_resolveTo[i] hakiosTexture], shown.color0_level = _resolveLevel[i];
			else shown.more[i - 1].texture = [_resolveTo[i] hakiosTexture], shown.more[i - 1].level = _resolveLevel[i];
		}
		[_commandBuffer hakiosGlyphPass:&shown progs:_glyphProgs];   /* (metal_glyphdump: only ever set when it is on) */
		_glyphProgs = 0;
	}
	if (_sdfSerial != 0) {   /* (metal_sdfdump: the SDF image as this pass left it; a parallel sub-encoder's pass is not read) */
		hm_sd_pass(_commandBuffer, _sdfSerial, _sdfTexture);   /* (claimed only outside a parallel sub-encoder) */
		[_sdfTexture release];
		_sdfTexture = nil;
		_sdfSerial = 0;
	}
	if (_sd3.serial != 0) {   /* (sdfdump 3: colour attachment 0 as the pass left it, its resolve when it resolves; a sub-encoder's pass has none) */
		hakios_metal_texture *src = _pass.color0;
		unsigned level = _pass.color0_level;

		if (_resolving[0] && _resolveTo[0] != nil) src = [_resolveTo[0] hakiosTexture], level = _resolveLevel[0];
		if (src != NULL) hm_sd3_pass(_commandBuffer, &_sd3, src, level, _sd3.serial > HM_SD3_PASSES ? [_sd3Input hakiosTexture] : NULL);
		memset(&_sd3, 0, sizeof(_sd3));
	}
	[_sd3Input release];   /* (the input's retain: the copy recorded above holds it from here) */
	_sd3Input = nil;
	/* the bindings were handed to hakios-metal at each draw, which holds them until the GPU is done */
	[_scratch release];
	_scratch = nil;
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end

@implementation HakiosMetalParallelRenderCommandEncoder

+ (void)load
{
	hm_adopt(self, @protocol(MTLParallelRenderCommandEncoder), "MTLParallelRenderCommandEncoder");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer pass:(const struct hakios_metal_render_pass *)pass
			       colorTexture:(HakiosMetalTexture *)texture descriptor:(MTLRenderPassDescriptor *)descriptor
{
	self = [super initWithCommandBuffer:commandBuffer];   /* retains the buffer; -endEncoding gives it back */
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_pass = *pass;
	_colorTexture = [texture retain];
	_descriptor = [descriptor copy];
	_subs = [[NSMutableArray alloc] init];
	_lock = [[NSLock alloc] init];
	return self;
}

- (void)dealloc
{
	for (NSValue *v in _subs) hakios_metal_cb_free((hakios_metal_cb *)[v pointerValue]);
	[_subs release];
	[_lock release];
	[_descriptor release];
	[_colorTexture release];
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }

/* a sub-encoder: the pass as the descriptor gave it for the first, loading what came before for the rest; storing
 * always, since the next one (or the resolve) reads it */
- (id)renderCommandEncoder
{
	struct hakios_metal_render_pass pass = _pass;
	hakios_metal_cb *sub = hakios_metal_cb_new([(HakiosMetalCommandQueue *)[_commandBuffer commandQueue] hakiosQueue]);
	if (sub != NULL) {
		hakios_metal_cb_skip_refused(sub, !hm_strict());
	}

	[_lock lock];
	const BOOL first = [_subs count] == 0;
	[_subs addObject:[NSValue valueWithPointer:sub]];
	[_lock unlock];
	if (!first) {
		pass.load_action = MTLLoadActionLoad;
		pass.depth_load_action = MTLLoadActionLoad;
		pass.stencil_load_action = MTLLoadActionLoad;
		for (unsigned i = 0; i < 7; i++) pass.more[i].load_action = MTLLoadActionLoad;
	}
	pass.store_action = MTLStoreActionStore;
	pass.depth_store_action = MTLStoreActionStore;
	pass.stencil_store_action = MTLStoreActionStore;
	for (unsigned i = 0; i < 7; i++) pass.more[i].store_action = MTLStoreActionStore;
	return [[[HakiosMetalRenderCommandEncoder alloc] initWithHakiosCommandBuffer:_commandBuffer pass:&pass colorTexture:_colorTexture
										  sub:sub] autorelease];
}

/* every sub-encoder stores (above); a resolve asked for here is read from the descriptor's store action at the end */
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
	if (index < 8) [[[_descriptor colorAttachments] objectAtIndexedSubscript:index] setStoreAction:action];
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { (void)options; (void)index; }
- (void)setDepthStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreAction:(MTLStoreAction)action { (void)action; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }

- (void)endEncoding
{
	hakios_metal_cb *cb = [_commandBuffer hakiosCommandBuffer];

	[_lock lock];
	for (NSValue *v in _subs) {
		hakios_metal_cb *sub = (hakios_metal_cb *)[v pointerValue];

		if (hakios_metal_cb_append(cb, sub) != 0) {
			hm_print("refused: a parallel render pass's sub-encoder: %s\n", hakios_metal_error());
		}
		hakios_metal_cb_free(sub);
	}
	const BOOL none = [_subs count] == 0;
	[_subs removeAllObjects];
	[_lock unlock];
	/* no sub-encoder at all: the pass's own Clear is still owed */
	if (none && hm_owes_clear(&_pass) && hakios_metal_cb_error(cb)[0] == '\0' && hakios_metal_cb_clear(cb, &_pass) != 0) {
		hm_print("refused: a parallel pass that only clears: %s\n", hakios_metal_error());
		hakios_metal_cb_refuse(cb, hakios_metal_error());
	}
	/* the resolves, once, over everything the sub-encoders drew */
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[_descriptor colorAttachments] objectAtIndexedSubscript:i];
		const MTLStoreAction a = [c storeAction];
		HakiosMetalTexture *from = (HakiosMetalTexture *)[c texture], *to = (HakiosMetalTexture *)[c resolveTexture];

		if (from == nil || to == nil || hakios_metal_cb_error(cb)[0] != '\0' ||
		    !(a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown)) {
			continue;
		}
		if (hakios_metal_cb_blit(cb, [from hakiosTexture], 0, 0, 0, (unsigned)[from width], (unsigned)[from height], [to hakiosTexture],
					 (unsigned)[c resolveLevel], 0, 0, (unsigned)[from width], (unsigned)[from height], 0) != 0) {
			hm_print("refused: the resolve of colour attachment %lu: %s\n", (unsigned long)i, hakios_metal_error());
			hakios_metal_cb_refuse(cb, hakios_metal_error());
		}
	}
	[super endEncoding];   /* MUST: the base class retains the command buffer and this is what releases it */
}

@end
