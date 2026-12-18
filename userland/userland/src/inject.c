/*
 * libhakios.dylib: code of ours inside stock Darwin programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/hakios-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   audiomxd     The audio server, whose HAL takes the counter for Apple's 24 MHz where this phone's is 19.2 MHz: its
 *                host clock constants are rewritten before it starts (audio_clock_patch, audio_clock.h), and a sampler says
 *                where a thread that burns processor time spends it (audio_sampler_start).
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of Darwin 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "board/gl.h"
#include "board/input.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define HAKIOS_GL "/hakios/lib/libhakios-gl.dylib"

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("hakios: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("hakios: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("hakios: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("hakios:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("hakios: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("hakios: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("hakios: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("hakios: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("hakios: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(context->uc_mcontext->__ss);
		lr = (uintptr_t)__darwin_arm_thread_state64_get_lr(context->uc_mcontext->__ss);
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)__darwin_arm_thread_state64_get_fp(context->uc_mcontext->__ss) : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("hakios: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("hakios: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("hakios: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	const char *argument = strstr(arguments, "glno=");

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (argument = argument != NULL ? argument + 5 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("hakios: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = strstr(arguments, "glyes=");
	for (argument = argument != NULL ? argument + 6 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("hakios: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("hakios: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("hakios: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("hakios:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("hakios: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("hakios: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("hakios: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

/* ---- backboardd: the window server stays on OpenGL ES ------------------------------------------ */

/*
 * With the Metal properties on the accelerator service (boot-arg metal=1) MTLCreateSystemDefaultDevice()
 * answers in every process, and the window server is the first to ask. Its road to Metal has no fork
 * in it: CA::WindowServer::EAGLServer's constructor (0x1883d1544) calls renderer() (0x1882e2548) with a
 * direct branch -- past the virtual table, so my_renderer() above never sees that first call -- and
 * renderer() calls CAMetalContextCreate() (0x18837b718), which is nothing but a dispatch_once around
 * MTLCreateSystemDefaultDevice(). A device that is not nil goes straight into
 * CA::OGL::new_metal_context() (0x18847efcc), where the renderer asks for its shaders:
 *
 *	quartzcore_bundle = [NSBundle bundleWithIdentifier:@"com.apple.QuartzCore"];
 *	assert(quartzcore_bundle != nil);				ogl-metal.mm:3305
 *	metallib_url = [quartzcore_bundle URLForResource:@"default" withExtension:@"metallib"];
 *	assert(metallib_url != nil);					ogl-metal.mm:3308 -- here
 *
 * The bundle is found; the resource is not, because QuartzCore.framework/default.metallib is not in
 * this image (darwin165/select-system.py drops every .metallib under the framework directories). That is
 * fourteen aborts in one boot with launchd restarting the server after each -- logs/135751-run.log --
 * and the window server is the one process that must not crash-loop: nothing is drawn at all while it
 * is down. The road that works here is the other one: renderer() falls back to
 * [EAGLContext initWithAPI:3] and CA::OGL::GLESContext when the device is nil, and behind EAGLContext
 * is our own OpenGL ES (userland/src/eagl.c, Mesa off-screen).
 *
 * So the device is taken out of this process before CoreAnimation can ask for it. Metal keeps every
 * device it has made in one static NSMutableArray, and MTLCreateSystemDefaultDevice() is no more than
 * "if that array holds exactly one object, return it" (its block, 0x181a3442c): an empty array answers
 * nil without a single instruction of Metal's being touched. The array is built on first use, so it
 * has to be asked for first -- and that creates the device object, which is exactly what
 * CoreAnimation's next instruction would have done anyway, so it costs this process nothing it was not
 * already paying. The device is retained and never released on purpose: what our driver's -dealloc
 * would do to a GPU this same process is drawing on through Mesa is not measured.
 *
 * Boot-arg camtl=1 leaves the device where it is, for the boot that means to put CoreAnimation on the
 * Metal road deliberately -- which needs QuartzCore's default.metallib in the image first, or this
 * same assertion comes back.
 */
#define MTL_DEVICE_ARRAY        0x1e1efe9a0UL   /* Metal's static NSMutableArray *_deviceArray */
#define CA_DETECT_DISPLAYS      0x1884da264UL   /* -[CAWindowServer _detectDisplays] */

extern id objc_retain(id object);

static void (*orig_detect_displays)(id server, SEL selector);

static void
keep_metal_from_core_animation(void)
{
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;
	unsigned long held;

	if (create == NULL) {
		say("hakios: metal: this process has no MTLCreateSystemDefaultDevice; nothing to keep\n");
		return;
	}
	if ((device = create()) == NULL) {
		say("hakios: metal: no device in this process; CoreAnimation keeps OpenGL ES by itself\n");
		return;
	}
	if ((array = *slot) == NULL) {
		say("hakios: metal: a device, but nothing at %#lx; the device list is NOT emptied\n",
		    MTL_DEVICE_ARRAY);
		return;
	}
	if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"),
	    objc_getClass("NSMutableArray"))) {
		say("hakios: metal: %#lx holds a %s, not Metal's device array; left alone\n", MTL_DEVICE_ARRAY,
		    object_getClassName(array));
		return;
	}
	held = ask(array, sel_registerName("count"));
	objc_retain(device);
	tell(array, sel_registerName("removeAllObjects"));
	say("hakios: metal: %s taken out of the window server (%lu in the list, %lu now); "
	    "MTLCreateSystemDefaultDevice() = %s\n", object_getClassName(device), held,
	    ask(array, sel_registerName("count")), create() != NULL ? "A DEVICE STILL" : "nil");
}

/*
 * -[CAWindowServer _detectDisplays] is the caller of CA::WindowServer::AppleDisplay::new_server(),
 * which builds the EAGLServer whose constructor asks for the device: the last Objective-C method on
 * the way in, and the only hook on this path that does not mean writing to Apple's code.
 */
static void
my_detect_displays(id server, SEL selector)
{
	static int once;

	if (!once) {
		once = 1;
		keep_metal_from_core_animation();
	}
	orig_detect_displays(server, selector);
}

/* (method is -[CAWindowServer _detectDisplays], already found where 16.5 has it: window_server_fixes) */
static void
window_server_keeps_opengl_es(Method method)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "camtl=1") != NULL) {
		say("hakios: camtl=1: CoreAnimation may have the Metal device (it needs "
		    "QuartzCore.framework/default.metallib in the image)\n");
		return;
	}
	orig_detect_displays = (void (*)(id, SEL))method_getImplementation(method);
	method_setImplementation(method, (IMP)my_detect_displays);
}

/*
 * backboardd refuses the display queries of other processes (CARenderServer's _XGetDisplays answers "not yet",
 * 0xFB294002) until StartWindowServer's last step, -[CAWindowServer enableOutOfProcessDisplayObservation]. A
 * process that asks sooner (chronod, started on demand: QuartzCore's query_displays() retries for five seconds,
 * then abort()s) is kept waiting by libhakios-chronod.dylib on this notification, whose state is 1 from then on.
 */
#define DISPLAYS_OPEN_NOTIFICATION "com.hakios.windowserver.displays-open"

static void (*orig_enable_observation)(id, SEL);

static void
my_enable_observation(id server, SEL selector)
{
	int token;

	orig_enable_observation(server, selector);
	if (notify_register_check(DISPLAYS_OPEN_NOTIFICATION, &token) == NOTIFY_STATUS_OK) {
		notify_set_state(token, 1);
	}
	notify_post(DISPLAYS_OPEN_NOTIFICATION);
	say("hakios: window server: displays open to other processes at uptime %.1f s\n",
	    (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e9);
}

static void
window_server_opens_displays(void)
{
	Class cls = objc_getClass("CAWindowServer");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("enableOutOfProcessDisplayObservation")) : NULL;

	if (method == NULL) {
		say("hakios: window server: no -enableOutOfProcessDisplayObservation; other processes are not told when displays open\n");
		return;
	}
	orig_enable_observation = (void (*)(id, SEL))method_getImplementation(method);
	method_setImplementation(method, (IMP)my_enable_observation);
}

static void
window_server_fixes(void)
{
	Class cls = objc_getClass("CAWindowServer");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("_detectDisplays")) : NULL;
	IMP detect = method ? method_getImplementation(method) : NULL;

	/*
	 * Every address of QuartzCore's in this part is 16.5's (20F66), the tables' as well as the code's,
	 * and this library also goes unchanged into the backboardd of Darwin 26 and 27, where they are
	 * something else or not mapped at all. Even reading a table to compare its entry is not safe
	 * there, so one method is looked at first, and nothing of QuartzCore's is read or written
	 * unless that method is where 16.5 has it.
	 */
	if (detect == NULL || (uintptr_t)detect != CA_DETECT_DISPLAYS + slide) {
		say("hakios: -[CAWindowServer _detectDisplays]: found %#lx, not 16.5's; the window server is left alone, "
		    "and CoreAnimation may take the Metal road\n", detect ? (uintptr_t)detect - slide : 0);
		return;
	}
	window_server_keeps_opengl_es(method);
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("hakios: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			/* (only into the table of the renderer whose function_supported was found where 16.5 has it) */
			if (orig_function_supported != NULL && sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
			    strstr(arguments, "glsb3=1") != NULL) {
				give_the_renderer_a_shader(40, shadow_blur_source);
			}
		}
	}
	say("hakios: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/*
 * CoreBrightness (-[BLControl waitForALSArrival], called while the window server starts) waits
 * five seconds for the ambient light sensor to turn up among the HID services. There is none
 * and none will come: do not wait for that.
 *
 * Wait for something else instead, at this convenient point: our own touch screen service.
 * backboardd takes for its touch screen a service that is there when its touch processing
 * starts, a moment later; one that turns up afterwards it does not notice. (For as long as
 * the five seconds were waited here, ours was always in time by accident.)
 */
static dispatch_semaphore_t input_services_made;

static void
wait_for_als_arrival(__unused id self, __unused SEL selector)
{
	if (input_services_made != NULL &&
	    dispatch_semaphore_wait(input_services_made, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
		say("hakios: input: no touch screen service after five seconds; going on without\n");
	}
}

__attribute__((unused)) static void
brightness_fixes(void)
{
	Class cls = objc_getClass("BLControl");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide) {
		say("hakios: -[BLControl waitForALSArrival]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)wait_for_als_arrival);
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on Darwin (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     10

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
	volatile long long report_interval;     /* the "ReportInterval" a client last set (microseconds; -1: none yet) */
};

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("hakios: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("hakios: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	/* how often a client (locationd) wants a sensor's samples: hid_motion.h */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		long long interval = -1;

		CFNumberGetValue(value, kCFNumberSInt64Type, &interval);
		((struct service *)refcon)->report_interval = interval;
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("hakios: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 *
 * KEPT, if not NULL, is given the service's own state, for a caller that reads what clients set on it.
 */
static IOHIDServiceClientRef
make_service_kept(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display,
    struct service **kept)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("HakiOS"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
	/* (the dictionary holds what it was given: these references are let go) */
	CFRelease(name);
	CFRelease(page_number);
	CFRelease(usage_number);
	CFRelease(zero);
	CFRelease(pairs);
	CFRelease(pair);
	/* the dictionary stays: it is what service_copy_property() answers from */
	made->properties = properties;
	made->report_interval = -1;
	if (kept != NULL) {
		*kept = made;
	}
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("hakios: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
	return make_service_kept(client, product, page, usage, display, NULL);
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static void
send_touch(IOHIDServiceClientRef screen, const struct hakios_touch *t)
{
	uint32_t change = t->type == HAKIOS_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != HAKIOS_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != HAKIOS_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == HAKIOS_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

/*
 * Whether the side button is held right now, for our code in SpringBoard (inject_sb.c,
 * lock_long_press()): kept as the state of a Darwin notification, 2 = held, 1 = released
 * (0, what a name nobody has set says, = not known), and set before the event is sent.
 */
static void
publish_lock_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_set_state(token, down ? 2 : 1);
}

static uint32_t buttons_held;           /* one bit for each button (HAKIOS_BUTTON_*) whose press was sent and not its release */

static void
send_button(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	uint32_t usage = t->finger == HAKIOS_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == HAKIOS_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == HAKIOS_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == HAKIOS_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->finger == HAKIOS_BUTTON_LOCK) {
		publish_lock_button(t->type == HAKIOS_BUTTON_DOWN);
	}
	if (t->type == HAKIOS_BUTTON_DOWN) {
		buttons_held |= 1u << t->finger;
	} else {
		buttons_held &= ~(1u << t->finger);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == HAKIOS_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/*
 * Where the samples that would have lifted them may be lost (the device given up on and opened again):
 * every finger that is down lifted where it was last, and every button that is held let go -- or the
 * window server keeps a finger on the screen, or the side button held, for good. (Only the input thread
 * sends touches and buttons in this library, so fingers[] and buttons_held are its own.)
 */
static void
release_all(IOHIDServiceClientRef screen, IOHIDServiceClientRef buttons)
{
	struct hakios_touch t = { .time = mach_absolute_time() };
	uint32_t held = buttons_held;

	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (fingers[i].touching) {
			t.type = HAKIOS_TOUCH_UP;
			t.finger = i;
			t.x = (uint32_t)(fingers[i].x * 65535 + 0.5);
			t.y = (uint32_t)(fingers[i].y * 65535 + 0.5);
			send_touch(screen, &t);
		}
	}
	t.type = HAKIOS_BUTTON_UP;
	t.x = t.y = 0;
	for (uint32_t b = 0; buttons != NULL && b < 32; b++) {
		if (held & (1u << b)) {
			t.finger = b;
			send_button(buttons, &t);
		}
	}
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 */
static bool touch_latency, touch_latency_events;   /* (touch_lat=2: also a line for every sample: each costs a console write) */
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

/* default on, cm_orient_fix=0 off: CoreMotion's CLOrientationNotifier::sendConfiguration looks before it calls (upstream 06ac0061) */
#include "coremotion_fix.h"
/* the phone's orientation, as a service of its own beside the touch screen and the buttons */
#include "hid_orientation.h"
/* ... and the accelerometer's samples, for Darwin's motion stack, as another */
#include "hid_motion.h"
/* ... and the gyroscope's rates, for the same, as a third */
#include "hid_gyro.h"
/* ... and the proximity sensor and the magnetometer, as a fourth and a fifth */
#include "hid_sensors.h"

/*
 * /dev/hakios-touch, opened for reading. One program may read it (board/input.c): while another does -- a
 * backboardd of before that is still going away -- the open is EBUSY, and is tried again each second
 * rather than leaving this one without touches for good. -1: it cannot be read at all (said why).
 */
static int
open_touch_device(void)
{
	int device;
	bool said = false;

	while ((device = open(HAKIOS_TOUCH_DEVICE, O_RDONLY)) < 0 && (errno == EBUSY || errno == EINTR)) {
		if (errno == EBUSY && !said) {
			say("hakios: input: %s: %s: waiting for the other reader to let it go\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
			said = true;
		}
		sleep(1);
	}
	if (device < 0) {
		say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
	} else if (said) {
		say("hakios: input: %s: ours now\n", HAKIOS_TOUCH_DEVICE);
	}
	return device;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct hakios_touch t, batch[64];
	unsigned count = 0, waking = 0;         /* waking: the fingers whose touch went into waking the display */
	int device;

	pthread_setname_np("hakios input");
	/* the touches' way in is the event system's own work, and at user-interactive QoS, as Apple's HID threads are: at the default QoS
	 * (inherited from the creator) it waits behind every busy thread of the P cluster, and a lower one prefers the E cores (amp=1) */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	{
		/*
		 * Measured (touch_lat=1): a sample waits 15-95 ms for this thread though the kernel wakes it at once -- it is
		 * behind the window server's busy threads of the same QoS. A fixed priority (round robin, 62: above every
		 * timeshare thread, under the kernel's) puts it ahead of them. Boot-arg touch_rt=0: not.
		 */
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;
		struct sched_param param = { .sched_priority = 62 };

		if (!(sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "touch_rt=0") != NULL)) {
			int error = pthread_setschedparam(pthread_self(), SCHED_RR, &param);

			if (error != 0) {
				say("hakios: input: fixed priority: %s\n", strerror(error));
			}
		}
	}
	{
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			touch_latency_events = strstr(arguments, "touch_lat=2") != NULL;
			touch_latency = touch_latency_events || strstr(arguments, "touch_lat=1") != NULL;
		}
		mach_timebase_info(&timebase);
	}
	device = open_touch_device();
	if (device < 0) {
		return NULL;
	}
	sleep(3);                       /* let backboardd get as far as starting its event server */
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("hakios: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("hakios.input", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
		    QOS_CLASS_USER_INTERACTIVE, 0)));
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true);
		if (screen == NULL) {
			say("hakios: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "HakiOS buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false);
		orientation_start(client);      /* (the phone's orientation, when the kernel follows it: hid_orientation.h) */
		motion_start(client);           /* (the accelerometer's samples, when the kernel gives them: hid_motion.h) */
		gyro_start(client);             /* (the gyroscope's rates, when the kernel gives them: hid_gyro.h) */
		sensors_start(client);          /* (the proximity sensor and the magnetometer, when the kernel gives them: hid_sensors.h) */
	}
	say("hakios: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	dispatch_semaphore_signal(input_services_made); /* see wait_for_als_arrival() */
	if (screen == NULL) {
		return NULL;
	}

	for (;;) {
		ssize_t got = read(device, batch, sizeof(batch));
		uint64_t read_at = mach_absolute_time();

		if (got <= 0 || got % (ssize_t)sizeof(t) != 0) {
			/*
			 * A signal (EINTR) took nothing: read again. Anything else may have taken samples with it: what is
			 * held is let go, and the device opened again -- the thread that ended here left the phone with no
			 * touch screen and no buttons until backboardd was started again, and with a finger held, if one was.
			 */
			if (got < 0 && errno == EINTR) {
				continue;
			}
			say("hakios: input: %s: %s: opening it again\n", HAKIOS_TOUCH_DEVICE, got < 0 ? strerror(errno) :
			    "not a whole sample");
			release_all(screen, buttons);
			waking = 0;
			close(device);
			sleep(1);
			if ((device = open_touch_device()) < 0) {
				return NULL;
			}
			continue;
		}

		/*
		 * The queue may hold several samples (this thread was late: the event system is slow to take an event, 7 to 130 ms
		 * a dispatch with the log on): of a run of moves of one finger only the last goes in -- their dispatch is what
		 * made the backlog (touches seconds late), and the position is where the finger is. The stamps stay the kernel's.
		 */
		for (size_t bi = 0; bi < (size_t)got / sizeof(t); bi++) {
		t = batch[bi];
		if (t.type == HAKIOS_TOUCH_MOVE && bi + 1 < (size_t)got / sizeof(t) && batch[bi + 1].type == HAKIOS_TOUCH_MOVE &&
		    batch[bi + 1].finger == t.finger) {
			continue;
		}
		if (count++ < 4) {
			say("hakios: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
		}
		if (t.type > HAKIOS_TOUCH_UP) {
			if (buttons != NULL) {
				send_button(buttons, &t);
			}
		} else if (t.type == HAKIOS_TOUCH_DOWN && (touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL) {
			/*
			 * The display is off and a tap is to wake it. The lock button is what wakes it here:
			 * press it for the finger, and keep the rest of this touch to ourselves.
			 */
			struct hakios_touch press = { .time = t.time, .type = HAKIOS_BUTTON_DOWN, .finger = HAKIOS_BUTTON_LOCK };

			send_button(buttons, &press);
			press.type = HAKIOS_BUTTON_UP;
			send_button(buttons, &press);
			waking |= 1u << (t.finger & 31);
		} else if (waking & (1u << (t.finger & 31))) {
			if (t.type == HAKIOS_TOUCH_UP) {
				waking &= ~(1u << (t.finger & 31));
			}
		} else {
			struct timespec c0, c1;
			static uint64_t cpu_sum, cpu_max;

			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
			send_touch(screen, &t);
			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
			if (touch_latency) {
				uint64_t cpu = (uint64_t)((c1.tv_sec - c0.tv_sec) * 1000000 + (c1.tv_nsec - c0.tv_nsec) / 1000);

				cpu_sum += cpu;
				cpu_max = cpu > cpu_max ? cpu : cpu_max;
				if (t.type == HAKIOS_TOUCH_UP) {
					say("touch: dispatch cpu time %llu us total, max %llu us (against the wall time of read->IOHID dispatch)\n", cpu_sum, cpu_max);
					cpu_sum = cpu_max = 0;
				}
				uint64_t sent_at = mach_absolute_time(), now_us_ = micros(sent_at);
				static uint64_t sum_pr, max_pr, sum_rs, max_rs, n_ev, since;
				uint64_t pr = micros(read_at) - micros(t.time), rs = micros(sent_at) - micros(read_at);

				sum_pr += pr; sum_rs += rs; n_ev++;
				max_pr = pr > max_pr ? pr : max_pr;
				max_rs = rs > max_rs ? rs : max_rs;
				static uint64_t g_t0, g_last, g_n, g_maxgap;
				static double g_x0, g_y0, g_x1, g_y1;

				if (t.type == HAKIOS_TOUCH_DOWN || g_n == 0) {
					g_t0 = micros(t.time); g_n = 0; g_maxgap = 0;
					g_x0 = t.x; g_y0 = t.y;
				} else if (micros(t.time) - g_last > g_maxgap) {
					g_maxgap = micros(t.time) - g_last;
				}
				g_last = micros(t.time); g_x1 = t.x; g_y1 = t.y; g_n++;
				if (t.type == HAKIOS_TOUCH_UP && g_last > g_t0) {
					/* the panel is 1080 x 2340: the gesture's length and speed in panel pixels, from the kernel's stamps */
					double dx = (g_x1 - g_x0) * 1080 / 65535, dy = (g_y1 - g_y0) * 2340 / 65535, us = (double)(g_last - g_t0);

					say("touch: gesture %llu samples in %.0f ms (%.0f Hz, longest gap %llu us), moved %.0f,%.0f px = %.0f px/s\n",
					    g_n, us / 1000, g_n * 1e6 / us, g_maxgap, dx, dy, sqrt(dx * dx + dy * dy) * 1e6 / us);
					g_n = 0;
				}
				if (since == 0) {
					since = now_us_;
				}
				if (now_us_ - since >= 5000000 || t.type == HAKIOS_TOUCH_UP) {
					say("touch: %llu events, kernel queue->user read avg/max %llu/%llu us, read->IOHID dispatch %llu/%llu us\n",
					    n_ev, sum_pr / n_ev, max_pr, sum_rs / n_ev, max_rs);
					sum_pr = max_pr = sum_rs = max_rs = n_ev = 0;
					since = now_us_;
				}
				if (touch_latency_events) {
					say("tl: i %u posted %llu read %llu sent %llu\n", t.type, micros(t.time), micros(read_at),
					    micros(mach_absolute_time()));
				}
			}
		}
		}
	}
}

static void
input_start(void)
{
	pthread_t thread;

	input_services_made = dispatch_semaphore_create(0);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("hakios: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service HakiosGPU says (it is there
 * before the first program runs, or not at all). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	if (access(HAKIOS_GL, R_OK) != 0) {
		return;                                 /* (an image built without it) */
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		functions_said_yes(arguments);
		compile_shaders_said = strstr(arguments, "glcompile=1") != NULL;
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				wanted = argument[3] != '0';
				told = 1;
			}
		}
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("hakios: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(HAKIOS_GL, RTLD_NOW)) == NULL) {
		say("hakios: %s: %s\n", HAKIOS_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "hakios_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "hakios_gl_function_refused");
}

/* ---- boot-arg dyldcount=1: who asks dyld which image an address is in -------------------------------------------
 *
 * The window server spent about half of its processor time in dyld's search for the image that holds an address
 * (APIs::findImageMappedAt: forEachImageTextSegment, forEachRegion and strncmp, a walk over the shared cache's images
 * for every question; hakios_prof=backboardd, logs/203533-run.log), and none of it inside the Metal plug-in's draw
 * calls (metal_fps=sample, logs/204443-run.log). These four are the ways in; each call is counted by the address it
 * returns to, and every five seconds the call sites that asked most are said, unslid for `ipsw dyld a2s` when they are
 * in the shared cache. Interposed for the life of the process (dyld applies an inserted library's __interpose to every
 * image); counted only with the boot-arg, a load and a branch otherwise.
 */
#include <ptrauth.h>
#include <stdatomic.h>
#include <stdbool.h>

extern bool _dyld_is_memory_immutable(const void *addr, size_t length);
extern const struct mach_header *dyld_image_header_containing_address(const void *addr);
extern const char *dyld_image_path_containing_address(const void *addr);

#define DC_SLOTS 512
static const char *const dc_api[] = { "dladdr", "_dyld_is_memory_immutable", "dyld_image_header_containing_address",
	"dyld_image_path_containing_address", "syslog", "vsyslog" };
static struct {
	_Atomic uintptr_t caller;
	_Atomic uint32_t count;
	uint32_t api;
} dc_seen[DC_SLOTS];
static int dc_on;
static _Atomic uint32_t dc_lost;

static void
dc_count(void *returns_to, uint32_t api)
{
	uintptr_t caller = (uintptr_t)ptrauth_strip(returns_to, ptrauth_key_return_address);

	if (!dc_on || caller == 0) {
		return;
	}
	for (unsigned i = (unsigned)(((caller >> 2) * 2654435761u) % DC_SLOTS), n = 0; n < DC_SLOTS; i = (i + 1) % DC_SLOTS, n++) {
		uintptr_t held = atomic_load_explicit(&dc_seen[i].caller, memory_order_relaxed);

		if (held == 0) {
			uintptr_t empty = 0;

			if (atomic_compare_exchange_strong(&dc_seen[i].caller, &empty, caller)) {
				dc_seen[i].api = api;
				held = caller;
			} else {
				held = empty;
			}
		}
		if (held == caller) {
			atomic_fetch_add_explicit(&dc_seen[i].count, 1, memory_order_relaxed);
			return;
		}
	}
	atomic_fetch_add_explicit(&dc_lost, 1, memory_order_relaxed);
}

static int
dc_dladdr(const void *addr, Dl_info *info)
{
	dc_count(__builtin_return_address(0), 0);
	return dladdr(addr, info);
}
static bool
dc_immutable(const void *addr, size_t length)
{
	dc_count(__builtin_return_address(0), 1);
	return _dyld_is_memory_immutable(addr, length);
}
static const struct mach_header *
dc_header(const void *addr)
{
	dc_count(__builtin_return_address(0), 2);
	return dyld_image_header_containing_address(addr);
}
static const char *
dc_path(const void *addr)
{
	dc_count(__builtin_return_address(0), 3);
	return dyld_image_path_containing_address(addr);
}

/* (and syslog: the sampler below found dyld working for syslog's os_log shim, called by something deeper) */
#include <syslog.h>
static void
dc_syslog(int priority, const char *format, ...)
{
	va_list ap;

	dc_count(__builtin_return_address(0), 4);
	va_start(ap, format);
	vsyslog(priority, format, ap);
	va_end(ap);
}
static void
dc_vsyslog(int priority, const char *format, va_list ap)
{
	dc_count(__builtin_return_address(0), 5);
	vsyslog(priority, format, ap);
}

#define DC_INTERPOSE(replacement, replacee)                                                                         \
	__attribute__((used)) static const struct {                                                                   \
		const void *with;                                                                                       \
		const void *what;                                                                                       \
	} dc_interpose_##replacee __attribute__((section("__DATA,__interpose"))) = { (const void *)&replacement,      \
		(const void *)&replacee }
DC_INTERPOSE(dc_dladdr, dladdr);
DC_INTERPOSE(dc_immutable, _dyld_is_memory_immutable);
DC_INTERPOSE(dc_header, dyld_image_header_containing_address);
DC_INTERPOSE(dc_path, dyld_image_path_containing_address);
DC_INTERPOSE(dc_syslog, syslog);
DC_INTERPOSE(dc_vsyslog, vsyslog);

static void *
dc_report(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);

	(void)unused;
	for (;;) {
		uint32_t total = 0, lost;

		sleep(5);
		lost = atomic_exchange(&dc_lost, 0);
		/* the eight call sites asked most, each taken out of the running as it is said */
		uint32_t counts[DC_SLOTS];

		for (unsigned i = 0; i < DC_SLOTS; i++) {
			counts[i] = atomic_exchange(&dc_seen[i].count, 0);
			total += counts[i];
		}
		say("hakios: dyldcount: %u questions in 5 s (%u from call sites past the %u counted)\n", total + lost, lost,
		    DC_SLOTS);
		for (unsigned k = 0; k < 8 && total != 0; k++) {
			unsigned best = DC_SLOTS;

			for (unsigned i = 0; i < DC_SLOTS; i++) {
				if (counts[i] != 0 && (best == DC_SLOTS || counts[i] > counts[best])) {
					best = i;
				}
			}
			if (best == DC_SLOTS) {
				break;
			}
			uintptr_t caller = atomic_load(&dc_seen[best].caller);
			Dl_info info = { 0 };
			const char *image = dladdr((const void *)caller, &info) && info.dli_fname != NULL ? info.dli_fname : "?";
			const char *base = strrchr(image, '/');

			say("hakios: dyldcount: %u %s from %#lx (%s %#lx)\n", counts[best], dc_api[dc_seen[best].api % 6],
			    (unsigned long)caller, base != NULL ? base + 1 : image,
			    (unsigned long)(caller >= cache && caller < cache + cache_length ? caller - slide
			    : caller - (uintptr_t)info.dli_fbase));
			counts[best] = 0;
		}
	}
	return NULL;
}

/*
 * The same question from the other end, because calls from the shared cache's own images to those four are not
 * interposed (the first boot with dyldcount=1 counted only the Metal plug-in's few): every millisecond each other
 * thread of the process is stopped, and when it stands inside dyld its frame chain is walked to the first return
 * address outside dyld and libdyld -- the code that asked. The walk reads through vm_read_overwrite, which a
 * frame pointer gone wrong cannot fault.
 */
#include <mach-o/dyld_images.h>
#include <os/log.h>
#include <mach-o/loader.h>
#include <mach-o/dyld.h>
#include <time.h>

#define DS_SLOTS 256
static struct {
	uintptr_t caller, caller2;
	uint32_t count;
} ds_seen[DS_SLOTS];
static uint32_t ds_samples, ds_in_dyld, ds_lost;

/* where an image's __TEXT lies, from its mach header in memory */
static void
text_range(const struct mach_header_64 *mh, uintptr_t *lo, uintptr_t *hi)
{
	const struct load_command *lc = (const struct load_command *)(mh + 1);

	*lo = *hi = 0;
	for (uint32_t i = 0; mh != NULL && i < mh->ncmds; i++) {
		if (lc->cmd == LC_SEGMENT_64 && strcmp(((const struct segment_command_64 *)lc)->segname, "__TEXT") == 0) {
			*lo = (uintptr_t)mh;
			*hi = *lo + (uintptr_t)((const struct segment_command_64 *)lc)->vmsize;
			return;
		}
		lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
	}
}

static void *
ds_sampler(void *unused)
{
	struct task_dyld_info di;
	mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
	uintptr_t dlo = 0, dhi = 0, llo = 0, lhi = 0, tlo = 0, thi = 0, alo = 0, ahi = 0;
	Dl_info me = { 0 }, trace = { 0 }, asl = { 0 };
	unsigned ticks = 0;

	(void)unused;
	if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&di, &n) == KERN_SUCCESS) {
		const struct dyld_all_image_infos *all = (const struct dyld_all_image_infos *)(uintptr_t)di.all_image_info_addr;

		text_range((const struct mach_header_64 *)all->dyldImageLoadAddress, &dlo, &dhi);
	}
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&dladdr, ptrauth_key_function_pointer), &me) && me.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)me.dli_fbase, &llo, &lhi);
	}
	/* (libsystem_trace and libsystem_asl as well: dyld was found working for syslog's os_log shim, and the code that
	 * asks is the caller of syslog, two libraries further out) */
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&os_log_type_enabled, ptrauth_key_function_pointer), &trace) &&
	    trace.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)trace.dli_fbase, &tlo, &thi);
	}
	if (dladdr((const void *)(uintptr_t)ptrauth_strip((void *)&vsyslog, ptrauth_key_function_pointer), &asl) && asl.dli_fbase != NULL) {
		text_range((const struct mach_header_64 *)asl.dli_fbase, &alo, &ahi);
	}
	say("hakios: dyldcount: dyld's text %#lx-%#lx, libdyld's %#lx-%#lx, %s's %#lx-%#lx, %s's %#lx-%#lx\n", (unsigned long)dlo,
	    (unsigned long)dhi, (unsigned long)llo, (unsigned long)lhi, trace.dli_fname ? trace.dli_fname : "?", (unsigned long)tlo,
	    (unsigned long)thi, asl.dli_fname ? asl.dli_fname : "?", (unsigned long)alo, (unsigned long)ahi);
	if (dlo == 0) {
		return NULL;
	}
	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t count = 0;
		const thread_t self = mach_thread_self();

		usleep(1000);
		if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				arm_thread_state64_t st;
				mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;

				if (threads[t] == self || thread_suspend(threads[t]) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
					const uintptr_t pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(st);

					ds_samples++;
					if (pc >= dlo && pc < dhi) {
						uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st), found[2] = { 0, 0 };
						unsigned got = 0;
						uintptr_t lr = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st),
						    ptrauth_key_return_address);

						ds_in_dyld++;
						if (!((lr >= dlo && lr < dhi) || (lr >= llo && lr < lhi) || (lr >= tlo && lr < thi) || (lr >= alo && lr < ahi))) {
							found[got++] = lr;
						}
						for (int d = 0; d < 40 && got < 2 && fp != 0 && (fp & 7) == 0; d++) {
							uint64_t frame[2];
							vm_size_t read = 0;

							if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame,
							    &read) != KERN_SUCCESS || read != sizeof(frame)) {
								break;
							}
							const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1],
							    ptrauth_key_return_address);

							if (ret != 0 && !((ret >= dlo && ret < dhi) || (ret >= llo && ret < lhi) || (ret >= tlo && ret < thi) ||
							    (ret >= alo && ret < ahi))) {
								found[got++] = ret;
							}
							fp = (uintptr_t)frame[0];
						}
						if (got != 0) {
							unsigned i = (unsigned)(((found[0] >> 2) * 2654435761u) % DS_SLOTS), k = 0;

							while (k < DS_SLOTS && ds_seen[i].caller != 0 && ds_seen[i].caller != found[0]) {
								i = (i + 1) % DS_SLOTS;
								k++;
							}
							if (k == DS_SLOTS) {
								ds_lost++;
							} else {
								ds_seen[i].caller = found[0];
								ds_seen[i].caller2 = found[1];
								ds_seen[i].count++;
							}
						}
					}
				}
				thread_resume(threads[t]);
				mach_port_deallocate(mach_task_self(), threads[t]);
			}
			vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads, count * sizeof(thread_t));
		}
		mach_port_deallocate(mach_task_self(), self);
		if (++ticks % 5000 != 0) {
			continue;
		}
		/* every five thousand looks (some five seconds and more): the callers dyld was found working for */
		say("hakios: dyldcount: %u threads seen running or waiting, %u of them inside dyld (%u callers past %u)\n",
		    ds_samples, ds_in_dyld, ds_lost, DS_SLOTS);
		for (unsigned k = 0; k < 10; k++) {
			unsigned best = DS_SLOTS;

			for (unsigned i = 0; i < DS_SLOTS; i++) {
				if (ds_seen[i].count != 0 && (best == DS_SLOTS || ds_seen[i].count > ds_seen[best].count)) {
					best = i;
				}
			}
			if (best == DS_SLOTS) {
				break;
			}
			Dl_info a = { 0 }, b = { 0 };
			const uintptr_t c1 = ds_seen[best].caller, c2 = ds_seen[best].caller2;
			const bool n1 = dladdr((const void *)c1, &a) != 0, n2 = c2 != 0 && dladdr((const void *)c2, &b) != 0;
			const char *i1 = n1 && a.dli_fname != NULL && strrchr(a.dli_fname, '/') ? strrchr(a.dli_fname, '/') + 1 : "?";
			const char *i2 = n2 && b.dli_fname != NULL && strrchr(b.dli_fname, '/') ? strrchr(b.dli_fname, '/') + 1 : "?";

			say("hakios: dyldcount: %u from %s %#lx (%s) <- %s %#lx (%s)\n", ds_seen[best].count, i1,
			    (unsigned long)(c1 - slide), n1 && a.dli_sname ? a.dli_sname : "?", i2, (unsigned long)(c2 - slide),
			    n2 && b.dli_sname ? b.dli_sname : "?");
			ds_seen[best].count = 0;
		}
		memset(ds_seen, 0, sizeof(ds_seen));
		ds_samples = ds_in_dyld = ds_lost = 0;
	}
	return NULL;
}

/*
 * Boot-arg edrstub=1: libEDR's client calls answer "no EDR" (-1) at once. The sampler above found the window
 * server's dyld time (15-25 % of its samples, logs/192544-run.log) in libEDR's client: with no server for
 * com.apple.libEDR.Notification (root26-darwin.sh removes it) initialize_client_context fails its bootstrap_look_up and
 * retries at once, and each pass of the retry loop logs five lines through os_log, each of which makes the shared
 * cache's dyld search its images for the address of the caller's log string. The calls are interposed (QuartzCore's
 * and IOMobileFramebuffer's go through them); without the boot-arg each one forwards to libEDR with its eight argument
 * registers. libEDR is linked weakly (build.sh), so on a system without it the stub is never reached.
 */
extern uintptr_t EDRCreateClientForDisplay(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t) __attribute__((weak_import));
extern uintptr_t EDRCreateClientForDisplayWithTimeoutAndCallback(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t, uintptr_t) __attribute__((weak_import));
extern uintptr_t EDRCreateClientWithTimeoutAndCallback(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t) __attribute__((weak_import));
extern uintptr_t EDRRegisterCallbackBlock(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t) __attribute__((weak_import));
extern uintptr_t EDRRegisterCallbackBlockOnQueue(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
    uintptr_t, uintptr_t) __attribute__((weak_import));
extern void EDRServerStartService(void) __attribute__((weak_import));
extern void EDRServerAddDisplay(int) __attribute__((weak_import));
extern float EDRGetDisplayHeadroom(unsigned) __attribute__((weak_import));
static volatile int edr_stub_on;
static volatile int edr_server_on;
static unsigned edr_stub_calls;
static unsigned edr_server_calls;

#define EDR_STUB(name)                                                                                                \
	static uintptr_t edr_##name(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f,         \
	    uintptr_t g, uintptr_t h)                                                                                     \
	{                                                                                                               \
		if (edr_stub_on) {                                                                                      \
			if (__atomic_fetch_add(&edr_stub_calls, 1, __ATOMIC_RELAXED) < 8) {                                    \
				say("hakios: edrstub: " #name " answered -1\n");                                              \
			}                                                                                                   \
			return (uintptr_t)-1;                                                                               \
		}                                                                                                       \
		if (edr_server_on) {                                                                                    \
			int result = (int)name(a, b, c, d, e, f, g, h);                                                       \
			if (__atomic_fetch_add(&edr_server_calls, 1, __ATOMIC_RELAXED) < 8) {                                  \
				say(result >= 0 ? "hakios: edr: client %d registered (" #name ")\n"                           \
				                : "hakios: edr: " #name " refused: %d\n", result);                              \
			}                                                                                                   \
			return (uintptr_t)(long)result;                                                                        \
		}                                                                                                       \
		return name(a, b, c, d, e, f, g, h);                                                                    \
	}                                                                                                               \
	DC_INTERPOSE(edr_##name, name)
EDR_STUB(EDRCreateClientForDisplay);
EDR_STUB(EDRCreateClientForDisplayWithTimeoutAndCallback);
EDR_STUB(EDRCreateClientWithTimeoutAndCallback);
EDR_STUB(EDRRegisterCallbackBlock);
EDR_STUB(EDRRegisterCallbackBlockOnQueue);

static float
edr_headroom(unsigned display)
{
	float headroom = EDRGetDisplayHeadroom(display);

	if (edr_server_on && __atomic_fetch_add(&edr_server_calls, 1, __ATOMIC_RELAXED) < 12) {
		say("hakios: edr: answered headroom %g (display %u)\n", (double)headroom, display);
	}
	return headroom;
}
DC_INTERPOSE(edr_headroom, EDRGetDisplayHeadroom);

/*
 * Boot-arg edrserver=1 (instead of edrstub=1): libEDR's own server in the window server, so that its clients get
 * an answer at once. Protocol (libEDR, Darwin 27; not MIG): EDRServerStartService checks in
 * com.apple.libEDR.Notification (bootstrap_check_in, a receive source on a queue of its own); each client request is
 * one message (ids 0..0x12: create client, register port, enable, limits ...); its sends to clients are
 * mach_msg(SEND_TIMEOUT, 1 ms), so a client that does not read never blocks it. CoreBrightness adds the displays
 * (EDRServerAddDisplay(id)) on a phone, and has no display here; they are added here. Nothing enables EDR for them:
 * the scaling factor stays at its default 1.0, so EDRGetDisplayHeadroom (the client's own: 1/max(factor, limits))
 * is 1.0 and clients see SDR only. root26-darwin.sh keeps the Mach service in backboardd's job for it
 * (backboardd is the one that checks in); without the server the name must not exist (edrstub=1).
 */
static void
edr_server_start(const char *arguments)
{
	if (strstr(arguments, "edrserver=1") == NULL) {
		return;
	}
	if (EDRServerStartService == NULL || EDRServerAddDisplay == NULL) {
		say("hakios: edr: libEDR has no server here, edrserver=1 ignored\n");
		return;
	}
	edr_stub_on = 0;
	edr_server_on = 1;
	EDRServerStartService();
	for (int display = 0; display < 3; display++) {
		EDRServerAddDisplay(display);
	}
	say("hakios: edr: server up (displays 0-2, SDR only)\n");
}

static void
edr_stub_start(const char *arguments)
{
	if (strstr(arguments, "edrserver=1") != NULL) {
		edr_server_start(arguments);
		return;
	}
	if (strstr(arguments, "edrstub=1") != NULL) {
		edr_stub_on = 1;
		say("hakios: edrstub=1: libEDR's client calls answer -1 (no EDR) at once\n");
	}
}

static void
dyld_count_start(const char *arguments)
{
	pthread_t thread;

	if (strstr(arguments, "dyldcount=1") == NULL) {
		return;
	}
	dc_on = 1;
	if (pthread_create(&thread, NULL, dc_report, NULL) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, ds_sampler, NULL) == 0) {
		pthread_detach(thread);
	}
	say("hakios: dyldcount=1: dyld's address-to-image questions counted by call site, and dyld's callers sampled\n");
}

/*
 * Boot-arg waitstack=1: where the window server's busy threads stand, running or waiting. Every two milliseconds each
 * other thread that has had processor time in the last 50 ms (one waiting for ever is left out) is stopped and its
 * program counter and first frames taken; every five seconds the stacks seen most often are said, each frame an
 * unslid address of the shared cache (ipsw dyld a2s on the host names it) or IMAGE+OFFSET for one outside it. What a
 * thread that draws a frame waits on between frames is then a stack among the first. CoreAnimation's own threads
 * (com.apple.coreanimation.*), whose stacks run deeper than the frames kept: waiting, the ten innermost frames, "|",
 * then the outermost; running, "run |" and the outermost alone -- which of the run loop's callouts it is in. (iOS 27.2:
 * the frame is drawn by IOMFBServer::thread_body's run loop on display_timer_callback; a frame_info thread beside it;
 * the render thread found waiting on the Metal plug-in's surface lock inside MetalContext::get_surface.
 * Also waitstack=app/appfull (Settings' main thread through each long run-loop turn, as waitstack=sb), waitstack=launch (its
 * main thread in its first 3 s and at each activation, see wa_start) and waitstack_app=NAME (another application for both).)
 */
#define WS_SLOTS 4096   /* (was 512: the running keys of one block alone overflowed it; ~800 KB of bss, window server only) */
#define WS_DEPTH 20
#define WS_THREADS 96
static struct {
	uint64_t key;
	uint32_t count;
	bool running;                   /* the thread's cpu time advanced since the previous tick (R), or not (W) */
	char name[20];
	uintptr_t frames[WS_DEPTH];
} ws_seen[WS_SLOTS];
static struct {
	mach_port_name_t port;
	uint64_t cpu;
	unsigned changed, seen;         /* (seen: the last look that found it; a thread gone is let go, its slot reused) */
	uint64_t changed_ns;            /* (when, by the uptime clock: how long ago it last ran, for the wait window) */
	unsigned run_samples, wait_samples, entry_samples;      /* this block's samples of the thread: R, W, and the W ones that are entries */
	char name[20];
} ws_threads[WS_THREADS];

static void
ws_frame(char *out, size_t size, uintptr_t address, uintptr_t cache, size_t cache_length)
{
	Dl_info info = { 0 };

	if (address >= cache && address < cache + cache_length) {
		snprintf(out, size, " %lx", (unsigned long)(address - slide));
	} else if (dladdr((const void *)address, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		snprintf(out, size, " %s+%lx", base != NULL ? base + 1 : info.dli_fname,
		    (unsigned long)(address - (uintptr_t)info.dli_fbase));
	} else {
		snprintf(out, size, " ?%lx", (unsigned long)address);
	}
}

static mach_port_t ws_main;            /* the process's main thread: its outer frames kept, as CoreAnimation's are */

/*
 * waitstack=sb: SpringBoard's main thread through each turn of its run loop that lasts over WS_TURN_MS -- what a tap
 * on an icon is followed by before the animation's first frame (some 200 ms on the phone). Every sample's whole stack
 * is counted, each return address once a sample; when the turn ends, "hakios: sbturn:" lines say how many samples it
 * had, the path the samples share (every address in half of them or more, from the outermost in: DEPTH:ADDRESS:COUNT)
 * and the addresses most often below it and the innermost frames -- where the time goes, as a call tree's hot path.
 */
#define WS_TURN_MS 30                           /* the default of boot-arg waitstack_ms=N (10..10000; the turn length in ms that is sampled) */
static unsigned ws_turn_ms = WS_TURN_MS;
#define WS_TURN_SLOTS 2048
static bool ws_turn_on;                         /* waitstack=sb */
static uintptr_t ws_main_lo, ws_main_hi;        /* the main thread's stack */
static volatile uint64_t ws_turn_woke;          /* mach time the main run loop woke; 0 while it waits */
static volatile uint64_t ws_turn_end;           /* mach time the main run loop last went back to waiting: the end of the last turn */
static volatile uint32_t ws_turns;              /* turns ended */
static struct {
	uintptr_t pc;
	uint32_t count, depth;
} ws_turn_pc[WS_TURN_SLOTS], ws_turn_leaf[WS_TURN_SLOTS];
static uint32_t ws_turn_samples, ws_turn_of;    /* samples of the turn being profiled; ws_turns + 1 at its start */
static uint64_t ws_turn_from;
/* the main thread's processor time (us) and the time (mach) at the turn's first and last samples: busy, or waiting
 * for a core, or for something else */
static uint64_t ws_turn_cpu[2], ws_turn_at[2];
/* waitstack=sbfull: every sample's whole stack of a long turn kept as well, and said after the aggregates
 * ("hakios: sbstack TURN SAMPLE PART: innermost first ..."), for a call tree to be made of it on the host */
#define WS_FULL_SAMPLES 256
#define WS_FULL_DEPTH 160
static bool ws_full_on;
static uintptr_t ws_full[WS_FULL_SAMPLES][WS_FULL_DEPTH];
static uint8_t ws_full_n[WS_FULL_SAMPLES];
static unsigned ws_full_count, ws_full_turn;

/*
 * The main thread's own account across a turn: user and system time (us), and the task's faults, page-ins,
 * copy-on-write faults and the thread's... (task_events_info: the whole task's, the main thread most of it in a long turn).
 * Said in the turn's line: whether a long turn is the code itself (user) or the kernel under it (system, faults).
 */
#define WS_RU_N 6
static uint64_t ws_ru_at[WS_RU_N], ws_ru_turn[WS_RU_N];

static void
ws_turn_rusage(uint64_t out[WS_RU_N])
{
	thread_basic_info_data_t bi;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
	task_events_info_data_t ev;
	mach_msg_type_number_t evcount = TASK_EVENTS_INFO_COUNT;
	const mach_port_t self = mach_thread_self();

	memset(out, 0, WS_RU_N * sizeof(out[0]));
	if (thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&bi, &count) == KERN_SUCCESS) {
		out[0] = (uint64_t)bi.user_time.seconds * 1000000 + (uint64_t)bi.user_time.microseconds;
		out[1] = (uint64_t)bi.system_time.seconds * 1000000 + (uint64_t)bi.system_time.microseconds;
	}
	mach_port_deallocate(mach_task_self(), self);
	if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &evcount) == KERN_SUCCESS) {
		out[2] = (uint64_t)ev.faults;
		out[3] = (uint64_t)ev.pageins;
		out[4] = (uint64_t)ev.cow_faults;
		out[5] = (uint64_t)ev.csw;
	}
}

static void
ws_turn_observer(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, __unused void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		ws_turn_woke = mach_absolute_time();
		ws_turn_rusage(ws_ru_at);
	} else if (activity == kCFRunLoopBeforeWaiting) {
		uint64_t now[WS_RU_N];

		ws_turn_end = mach_absolute_time();
		ws_turn_rusage(now);
		for (unsigned i = 0; i < WS_RU_N; i++) ws_ru_turn[i] = now[i] - ws_ru_at[i];
		ws_turn_woke = 0;
		ws_turns++;
	}
}

static void
ws_turn_count(uintptr_t pc, uint32_t depth, bool leaf)
{
	__typeof__(ws_turn_pc[0]) *table = leaf ? ws_turn_leaf : ws_turn_pc;
	unsigned i = (unsigned)((pc >> 2) * 2654435761u % WS_TURN_SLOTS);

	for (unsigned k = 0; k < WS_TURN_SLOTS; k++, i = (i + 1) % WS_TURN_SLOTS) {
		if (table[i].count == 0 || table[i].pc == pc) {
			table[i].pc = pc;
			table[i].count++;
			if (table[i].count == 1 || depth < table[i].depth) table[i].depth = depth;
			return;
		}
	}
}

/*
 * snprintf answers what it would have written, not what it did: a frame named by a long library name can take a
 * line past its end, and the next append's size (sizeof(line) - used) would then wrap around to a huge one.
 */
static size_t
ws_clamp(size_t used, size_t size)
{
	return used < size - 1 ? used : size - 1;
}

/* (the samples of threads whose slot was reused within a block: reported as "thread [gone]") */
static unsigned ws_gone_run, ws_gone_wait, ws_gone_entry;
#define WS_WAIT_NS 200000000ull         /* a thread not running is sampled (W) every tick for this long after it last ran */

static void
ws_turn_say(uintptr_t cache, size_t cache_length)
{
	static mach_timebase_info_data_t tb;
	char line[960];
	size_t used;
	unsigned said = 0;

	if (tb.denom == 0) mach_timebase_info(&tb);
	/* the turn's start (the run loop woke) and end (it went back to waiting), uptime in ms on the clock of CLOCK_MONOTONIC */
	{
		const uint64_t endAt = ws_turn_end >= ws_turn_from ? ws_turn_end : ws_turn_at[1];
		const unsigned long long startMs = ws_turn_from * tb.numer / tb.denom / 1000000;
		const unsigned long long endMs = endAt * tb.numer / tb.denom / 1000000;

		say("hakios: sbturn: %u samples of the main thread, the turn %llu ms or more, start %llu.%03llu s end %llu.%03llu s; "
		    "from its first sample to its last %llu ms, the thread on a core %llu ms of them\n", ws_turn_samples,
		    (unsigned long long)((mach_absolute_time() - ws_turn_from) * tb.numer / tb.denom / 1000000),
		    startMs / 1000, startMs % 1000, endMs / 1000, endMs % 1000,
		    (unsigned long long)((ws_turn_at[1] - ws_turn_at[0]) * tb.numer / tb.denom / 1000000),
		    (unsigned long long)((ws_turn_cpu[1] - ws_turn_cpu[0]) / 1000));
		say("hakios: sbturn ru: user %llu ms system %llu ms, faults %llu, pageins %llu, cow %llu, switches %llu (the task's)\n",
		    (unsigned long long)(ws_ru_turn[0] / 1000), (unsigned long long)(ws_ru_turn[1] / 1000), (unsigned long long)ws_ru_turn[2],
		    (unsigned long long)ws_ru_turn[3], (unsigned long long)ws_ru_turn[4], (unsigned long long)ws_ru_turn[5]);
	}
	/* the shared path, from the outermost in */
	used = (size_t)snprintf(line, sizeof(line), "hakios: sbturn path:");
	for (uint32_t d = 0; d < 64; d++) {
		for (unsigned i = 0; i < WS_TURN_SLOTS; i++) {
			if (ws_turn_pc[i].count == 0 || ws_turn_pc[i].depth != d || ws_turn_pc[i].count * 2 < ws_turn_samples) continue;
			if (used > sizeof(line) - 48) {
				snprintf(line + used, sizeof(line) - used, "\n");
				write(2, line, strlen(line));
				used = (size_t)snprintf(line, sizeof(line), "hakios: sbturn path:");
			}
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, " %u:", d), sizeof(line));
			ws_frame(line + used, sizeof(line) - used, ws_turn_pc[i].pc, cache, cache_length);
			used += strlen(line + used);
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, ":%u", ws_turn_pc[i].count),
			    sizeof(line));
			ws_turn_pc[i].count = 0;   /* (said) */
		}
	}
	snprintf(line + used, sizeof(line) - used, "\n");
	write(2, line, strlen(line));
	/* below it: the addresses seen most often, then the innermost frames */
	for (int leaf = 0; leaf < 2; leaf++) {
		__typeof__(ws_turn_pc[0]) *table = leaf ? ws_turn_leaf : ws_turn_pc;

		used = (size_t)snprintf(line, sizeof(line), "hakios: sbturn %s:", leaf ? "innermost" : "below");
		for (said = 0; said < 24; said++) {
			unsigned best = WS_TURN_SLOTS;

			for (unsigned i = 0; i < WS_TURN_SLOTS; i++) {
				if (table[i].count != 0 && (best == WS_TURN_SLOTS || table[i].count > table[best].count)) best = i;
			}
			if (best == WS_TURN_SLOTS || table[best].count * 20 < ws_turn_samples || used > sizeof(line) - 48) break;
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, " %u:", table[best].depth),
			    sizeof(line));
			ws_frame(line + used, sizeof(line) - used, table[best].pc, cache, cache_length);
			used += strlen(line + used);
			used = ws_clamp(used + (size_t)snprintf(line + used, sizeof(line) - used, ":%u", table[best].count),
			    sizeof(line));
			table[best].count = 0;
		}
		snprintf(line + used, sizeof(line) - used, "\n");
		write(2, line, strlen(line));
	}
	/* (waitstack=sbfull: each sample's stack, in parts of 60 frames: the console cuts a line at 1022 characters) */
	ws_full_turn++;
	for (unsigned k = 0; k < ws_full_count; k++) {
		for (unsigned from = 0, part = 0; from < ws_full_n[k]; from += 60, part++) {
			used = (size_t)snprintf(line, sizeof(line), "hakios: sbstack %u %u %u:", ws_full_turn, k, part);
			for (unsigned i = from; i < ws_full_n[k] && i < from + 60 && used < sizeof(line) - 40; i++) {
				ws_frame(line + used, sizeof(line) - used, ws_full[k][i], cache, cache_length);
				used += strlen(line + used);
			}
			snprintf(line + used, sizeof(line) - used, "\n");
			write(2, line, strlen(line));
		}
	}
	ws_full_count = 0;
	memset(ws_turn_pc, 0, sizeof(ws_turn_pc));
	memset(ws_turn_leaf, 0, sizeof(ws_turn_leaf));
	ws_turn_samples = 0;
}

/*
 * waitstack=metal: a profile of where the window server's threads spend their time inside the Metal plug-in. A running
 * sample is counted by the innermost frame in HakiosMetal (where the plug-in is, or what it called), its caller in
 * HakiosMetal, and the pc when that is outside the plug-in (memcpy, malloc, a lock): a few hundred keys, not one per
 * instruction as waitstack=1's running stacks, whose table overflowed at 512: now 4096 slots). Said as waitstack=1's lines
 * are, the frames "?3 PC LR" (the real pc and lr when the thread is outside the plug-in) or "?3 LIBPC HakiosMetal+A
 * HakiosMetal+B" (LIBPC ?4 when the pc is in the plug-in).
 */
static bool ws_metal_on;
static uintptr_t ws_metal_lo, ws_metal_hi;
/*
 * A thread is sampled while it runs and for 200 ms after it last ran (a longer-idle thread is parked, not busy; waitstack=sb's
 * main thread: 25 ticks). The key says which: R (its cpu time advanced since the previous tick: it was running) or W (not:
 * it is waiting; W counts wait TIME up to the 200 ms cap after its last run, a wait entry being its first tick, which the
 * thread line counts apart as "entries"), "hakios: waitstack: N [name] R|W frames...". A thread whose slot was reused within
 * the block adds to "thread [gone]" (its samples are in the keys all the same). Running samples outside the plug-in carry the
 * real pc and lr (not 4 KB pages). Per block: the 24 most frequent running keys, then the 24 most frequent waiting ones,
 * then "hakios: waitstack: thread [name] R running W waiting (E of them entries) samples" for each thread seen.
 */

static bool
ws_metal_find(void)
{
	if (ws_metal_hi != 0) return true;
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
		const struct load_command *lc;

		if (name == NULL || mh == NULL || strstr(name, "HakiosMetal.bundle/HakiosMetal") == NULL) continue;
		lc = (const struct load_command *)(mh + 1);
		const struct segment_command_64 *text = NULL;
		const struct uuid_command *uuid = NULL;

		for (uint32_t k = 0; k < mh->ncmds; k++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
			if (lc->cmd == LC_SEGMENT_64 && strcmp(((const struct segment_command_64 *)lc)->segname, "__TEXT") == 0) {
				text = (const struct segment_command_64 *)lc;
			} else if (lc->cmd == LC_UUID) {
				uuid = (const struct uuid_command *)lc;
			}
		}
		if (text != NULL) {
			char id[40] = "-";

			if (uuid != NULL) {
				snprintf(id, sizeof(id), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
				    uuid->uuid[0], uuid->uuid[1], uuid->uuid[2], uuid->uuid[3], uuid->uuid[4], uuid->uuid[5],
				    uuid->uuid[6], uuid->uuid[7], uuid->uuid[8], uuid->uuid[9], uuid->uuid[10], uuid->uuid[11],
				    uuid->uuid[12], uuid->uuid[13], uuid->uuid[14], uuid->uuid[15]);
			}
			ws_metal_lo = (uintptr_t)mh;
			ws_metal_hi = (uintptr_t)mh + text->vmsize;
			say("hakios: waitstack=metal: the plug-in %s at %p, %llu KB of text, LC_UUID %s\n", name, (void *)mh,
			    (unsigned long long)(text->vmsize >> 10), id);
			return true;
		}
	}
	return false;
}

static void *
ws_sampler(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);
	unsigned ticks = 0, samples = 0, lost = 0;
	bool say_turn_after = false;

	(void)unused;
	pthread_setname_np("hakios.waitstack");
	/*
	 * waitstack=metal: the sampler on the realtime band. The window server's render thread runs at 54 (fixed) and a
	 * sampler at 31 then runs only once it has stopped: 22000 samples in 5 s caught it running some 25 times while ps
	 * gave it 83% of a core. A time-constraint thread preempts it, as a profiler's interrupt would.
	 */
	if (ws_metal_on) {
		mach_timebase_info_data_t tb;
		thread_time_constraint_policy_data_t tc;

		mach_timebase_info(&tb);
		tc.period = (uint32_t)(2000000ull * tb.denom / tb.numer);
		tc.computation = (uint32_t)(1000000ull * tb.denom / tb.numer);
		tc.constraint = (uint32_t)(2000000ull * tb.denom / tb.numer);
		tc.preemptible = 1;
		if (thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc,
		    THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS) {
			say("hakios: waitstack=metal: the sampler could not be made realtime: its samples miss the render thread\n");
		}
	}
	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t count = 0;
		const thread_t self = mach_thread_self();

		usleep(2000);
		ticks++;
		/* (looked for here, with no thread stopped: dyld's list is behind its lock, which a stopped thread may hold) */
		if (ws_metal_on && ws_metal_hi == 0 && ticks % 500 == 1) {
			(void)ws_metal_find();
		}
		if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
			for (mach_msg_type_number_t t = 0; t < count; t++) {
				thread_basic_info_data_t basic;
				thread_extended_info_data_t ext;
				mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT, en = THREAD_EXTENDED_INFO_COUNT;
				arm_thread_state64_t st;
				mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;
				uint64_t cpu;
				unsigned slot;
				bool active, running;

				if (threads[t] == self || thread_info(threads[t], THREAD_BASIC_INFO, (thread_info_t)&basic, &bn) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				cpu = (uint64_t)basic.user_time.seconds * 1000000 + basic.user_time.microseconds +
				    (uint64_t)basic.system_time.seconds * 1000000 + basic.system_time.microseconds;
				for (slot = 0; slot < WS_THREADS && ws_threads[slot].port != threads[t]; slot++) {
				}
				if (slot == WS_THREADS) {
					for (slot = 0; slot < WS_THREADS && ws_threads[slot].port != 0 && ws_threads[slot].seen + 1 >= ticks; slot++) {
					}
					if (slot == WS_THREADS) {
						mach_port_deallocate(mach_task_self(), threads[t]);
						continue;
					}
					ws_gone_run += ws_threads[slot].run_samples;
					ws_gone_wait += ws_threads[slot].wait_samples;
					ws_gone_entry += ws_threads[slot].entry_samples;
					ws_threads[slot].port = 0;
				}
				ws_threads[slot].seen = ticks;
				if (ws_threads[slot].port != threads[t]) {
					ws_threads[slot].port = threads[t];
					ws_threads[slot].cpu = cpu;
					ws_threads[slot].changed = 0;
					ws_threads[slot].changed_ns = 0;
					ws_threads[slot].run_samples = ws_threads[slot].wait_samples = ws_threads[slot].entry_samples = 0;
					ws_threads[slot].name[0] = 0;
				} else if (ws_threads[slot].cpu != cpu) {
					ws_threads[slot].cpu = cpu;
					ws_threads[slot].changed = ticks;
					ws_threads[slot].changed_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
				}
				/*
				 * R: the cpu time advanced since the previous tick (it was running). W: it did not (it is waiting), and
				 * is sampled every tick for WS_WAIT_NS after it last ran, so W counts wait TIME as waitstack always did,
				 * not only the entry into the wait (the first W tick after a run is also counted as an entry, E, in the
				 * thread's line). A parked thread, idle for longer, is not sampled. SpringBoard's main thread in
				 * waitstack=sb keeps its 25 ticks: the long turns that mode explains wait on locks and mach_msg.
				 */
				running = ws_threads[slot].changed == ticks;
				if (threads[t] == ws_main && ws_turn_on) {
					/* (and through the whole of a turn the run loop is in: a block longer than 25 ticks inside it is sampled too) */
					active = ws_threads[slot].changed != 0 && (ticks - ws_threads[slot].changed <= 25 || ws_turn_woke != 0);
				} else {
					active = ws_threads[slot].changed != 0 &&
					    (running || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - ws_threads[slot].changed_ns <= WS_WAIT_NS);
				}
				if (!active || thread_suspend(threads[t]) != KERN_SUCCESS) {
					mach_port_deallocate(mach_task_self(), threads[t]);
					continue;
				}
				if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
					uintptr_t frames[WS_DEPTH] = { 0 }, all[160], fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
					unsigned got = 0, n = 0;
					uint64_t key = 1469598103934665603ull;
					/* (the main thread's stack in waitstack=sb read where it lies, inside its bounds, and deeper: SpringBoard's
					 * run past 64 frames, and a read through the kernel for each frame kept it stopped the longer) */
					const bool direct = threads[t] == ws_main && ws_turn_on && ws_main_hi > ws_main_lo;
					const unsigned most = direct ? 160 : 64;

					all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
					all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st), ptrauth_key_return_address);
					for (int d = 0; d < 200 && n < most && fp != 0 && (fp & 7) == 0; d++) {
						uint64_t frame[2];
						vm_size_t read = 0;

						if (direct) {
							if (fp < ws_main_lo || fp + sizeof(frame) > ws_main_hi) break;
							memcpy(frame, (const void *)fp, sizeof(frame));
						} else if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame,
						    &read) != KERN_SUCCESS || read != sizeof(frame)) {
							break;
						}
						const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);

						if (ret != 0 && ret != all[n - 1]) {
							all[n++] = ret;
						}
						fp = (uintptr_t)frame[0];
					}
					/* (waitstack=sb: the main thread's whole stack in a long turn, ws_turn_say) */
					if (threads[t] == ws_main && ws_turn_on) {
						static mach_timebase_info_data_t tb;
						const uint64_t woke = ws_turn_woke, now = mach_absolute_time();

						if (tb.denom == 0) mach_timebase_info(&tb);
						bool long_turn = woke != 0 && (now - woke) * tb.numer / tb.denom > ws_turn_ms * 1000000ull;

						if (long_turn && ws_turn_of != ws_turns + 1 && ws_turn_samples != 0) {
							/*
							 * (the last turn is said once the main thread runs again, not while it is stopped: it may be
							 * stopped holding dyld's lock or malloc's, which saying it takes -- and this sample waits
							 * for the next look)
							 */
							say_turn_after = true;
							long_turn = false;
						}
						if (long_turn) {
							if (ws_turn_of != ws_turns + 1) {
								ws_turn_of = ws_turns + 1;
								ws_turn_from = woke;
								ws_turn_cpu[0] = cpu;
								ws_turn_at[0] = now;
							}
							ws_turn_cpu[1] = cpu;
							ws_turn_at[1] = now;
							ws_turn_samples++;
							for (unsigned i = 0; i < n; i++) {
								bool again = false;

								for (unsigned j = 0; j < i && !again; j++) again = all[j] == all[i];
								if (!again) ws_turn_count(all[i], n - 1 - i, false);
							}
							ws_turn_count(all[0], 0, true);
							if (ws_full_on && ws_full_count < WS_FULL_SAMPLES) {
								memcpy(ws_full[ws_full_count], all, n * sizeof(all[0]));
								ws_full_n[ws_full_count++] = (uint8_t)n;
							}
						}
					}
					ext.pth_name[0] = 0;
					thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &en);
					/* CoreAnimation's threads (waitstack=1): the two innermost frames, a 0, and the outermost ones -- which
					 * of the run loop's callouts it is in; every other thread its innermost frames */
					uint32_t insn = 0;
					vm_size_t insn_read = 0;
					if (ws_metal_on && ws_metal_hi != 0 &&
					    !(vm_read_overwrite(mach_task_self(), (vm_address_t)(all[0] - 4), 4, (vm_address_t)(uintptr_t)&insn,
					    &insn_read) == KERN_SUCCESS && insn_read == 4 && insn == 0xd4001001u)) {
						unsigned m = 0;

						while (m < n && (all[m] < ws_metal_lo || all[m] >= ws_metal_hi)) m++;
						if (m == n) {
							/* (not in the plug-in: its real pc and lr, which the shared cache's symbols name) */
							frames[got++] = 3;
							frames[got++] = all[0];
							frames[got++] = n > 1 ? all[1] : 4;
						} else {
							unsigned c = m + 1;

							while (c < n && (all[c] < ws_metal_lo || all[c] >= ws_metal_hi)) c++;
							frames[got++] = 3;
							frames[got++] = m == 0 ? 4 : all[0];   /* (4: the pc is in the plug-in itself) */
							frames[got++] = all[m];
							frames[got++] = c < n ? all[c] : 4;
						}
					} else if ((strncmp(ext.pth_name, "com.apple.coreanim", 18) == 0 || threads[t] == ws_main) && n > WS_DEPTH) {
						uint32_t before = 0;
						vm_size_t read = 0;
						/* in a system call (the instruction before the pc an svc): where it waits; running: anywhere, 2 */
						const bool waiting = vm_read_overwrite(mach_task_self(), (vm_address_t)(all[0] - 4), 4,
						    (vm_address_t)(uintptr_t)&before, &read) == KERN_SUCCESS && read == 4 && before == 0xd4001001u;

						/* waiting: its ten innermost frames (who asked for the lock or the message), then the
						 * outermost nine; running: only where in the run loop */
						const unsigned inner = waiting ? 10 : 0;

						if (!waiting) {
							frames[got++] = 2;
						}
						for (unsigned i = 0; i < inner && i < n; i++) {
							frames[got++] = all[i];
						}
						frames[got++] = 1;
						for (unsigned i = n > WS_DEPTH - got ? n - (WS_DEPTH - got) : 0; i < n && got < WS_DEPTH; i++) {
							frames[got++] = all[i];
						}
					} else {
						for (unsigned i = 0; i < n && got < WS_DEPTH; i++) {
							frames[got++] = all[i];
						}
					}
					for (unsigned i = 0; i < WS_DEPTH; i++) {
						key = (key ^ frames[i]) * 1099511628211ull;
					}
					key = (key ^ (running ? 'R' : 'W')) * 1099511628211ull;
					for (const char *c = ext.pth_name; *c != 0 && c < ext.pth_name + 19; c++) {
						key = (key ^ (uint8_t)*c) * 1099511628211ull;
					}
					samples++;
					strlcpy(ws_threads[slot].name, ext.pth_name, sizeof(ws_threads[slot].name));
					if (running) {
						ws_threads[slot].run_samples++;
					} else {
						ws_threads[slot].wait_samples++;
						if (ws_threads[slot].changed + 1 == ticks) ws_threads[slot].entry_samples++;
					}
					{
						unsigned i = (unsigned)(key % WS_SLOTS), k = 0;

						while (k < WS_SLOTS && ws_seen[i].count != 0 && ws_seen[i].key != key) {
							i = (i + 1) % WS_SLOTS;
							k++;
						}
						if (k == WS_SLOTS) {
							lost++;
						} else {
							if (ws_seen[i].count == 0) {
								ws_seen[i].key = key;
								ws_seen[i].running = running;
								memcpy(ws_seen[i].frames, frames, sizeof(frames));
								strlcpy(ws_seen[i].name, ext.pth_name, sizeof(ws_seen[i].name));
							}
							ws_seen[i].count++;
						}
					}
				}
				thread_resume(threads[t]);
				if (say_turn_after) {
					say_turn_after = false;
					ws_turn_say(cache, cache_length);       /* (the main thread running again: see above) */
				}
				mach_port_deallocate(mach_task_self(), threads[t]);
			}
			vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads, count * sizeof(thread_t));
		}
		mach_port_deallocate(mach_task_self(), self);
		if (ws_turn_samples != 0 && ws_turn_of != ws_turns + 1) {
			ws_turn_say(cache, cache_length);   /* (the long turn is over) */
		}
		if (ticks % 2500 != 0) {
			continue;
		}
		say("hakios: waitstack: %u samples of busy threads in 5 s (%u stacks past %u)\n", samples, lost, WS_SLOTS);
		for (unsigned pass = 0; pass < 2; pass++)
		for (unsigned k = 0; k < 24; k++) {
			unsigned best = WS_SLOTS;
			char line[900];
			size_t used;

			for (unsigned i = 0; i < WS_SLOTS; i++) {
				if (ws_seen[i].count != 0 && ws_seen[i].running == (pass == 0) && (best == WS_SLOTS || ws_seen[i].count > ws_seen[best].count)) {
					best = i;
				}
			}
			if (best == WS_SLOTS || ws_seen[best].count < 5) {
				break;
			}
			used = (size_t)snprintf(line, sizeof(line), "hakios: waitstack: %u [%s] %c", ws_seen[best].count,
			    ws_seen[best].name[0] != 0 ? ws_seen[best].name : "-", ws_seen[best].running ? 'R' : 'W');
			for (unsigned i = 0; i < WS_DEPTH && ws_seen[best].frames[i] != 0 && used < sizeof(line) - 40; i++) {
				if (ws_seen[best].frames[i] == 1 || ws_seen[best].frames[i] == 2) {
					used += (size_t)snprintf(line + used, sizeof(line) - used, ws_seen[best].frames[i] == 1 ? " |" : " run");
					continue;
				}
				ws_frame(line + used, sizeof(line) - used, ws_seen[best].frames[i], cache, cache_length);
				used += strlen(line + used);
			}
			snprintf(line + used, sizeof(line) - used, "\n");
			write(2, line, strlen(line));
			ws_seen[best].count = 0;
		}
		for (unsigned i = 0; i < WS_THREADS; i++) {
			char line[160];   /* (a 19-character thread name and three counts need about 106) */

			if (ws_threads[i].port != 0 && ws_threads[i].run_samples + ws_threads[i].wait_samples != 0) {
				snprintf(line, sizeof(line), "hakios: waitstack: thread [%s] %u running %u waiting (%u of them entries) samples\n",
				    ws_threads[i].name[0] != 0 ? ws_threads[i].name : "-", ws_threads[i].run_samples,
				    ws_threads[i].wait_samples, ws_threads[i].entry_samples);
				write(2, line, strlen(line));
			}
			ws_threads[i].run_samples = ws_threads[i].wait_samples = ws_threads[i].entry_samples = 0;
		}
		if (ws_gone_run + ws_gone_wait != 0) {
			char line[160];

			snprintf(line, sizeof(line), "hakios: waitstack: thread [gone] %u running %u waiting (%u of them entries) samples\n",
			    ws_gone_run, ws_gone_wait, ws_gone_entry);
			write(2, line, strlen(line));
		}
		ws_gone_run = ws_gone_wait = ws_gone_entry = 0;
		memset(ws_seen, 0, sizeof(ws_seen));
		samples = lost = 0;
	}
	return NULL;
}

/*
 * Boot-arg waitstack=rt: the window server's render thread (CoreAnimation's CA::WindowServer::IOMFBServer::thread_body,
 * render_for_time) sampled every millisecond, and its stacks of one long frame said afterwards. waitstack=1 keeps only the
 * outermost frames of 24 stacks over 5 s; this keeps the last RT_N samples (about a quarter of a second), each with its
 * mach_absolute_time and up to RT_DEPTH frames, innermost first. The Metal plug-in (HakiosMetalCA.m) calls hakios_rt_dump
 * for a frame of 45 ms or more with the frame's start and end. The sampler takes no lock: thread_get_state and a walk of
 * the frame pointers through vm_read_overwrite, as ws_sampler does; the ring is a seqlock, read by the dump without a lock.
 * The render thread is the busiest of the threads named com.apple.coreanim* (looked for again every half second).
 *
 * Lines, one per distinct folded stack in the window, innermost frame first, frames as waitstack=1 says them (an unslid
 * cache address, or Image+offset), cut into parts of under ~1000 characters:
 *   hakios: rt TAG window: N samples, D distinct stacks, from X ms to Y ms of the frame (the ring held M of them)
 *   hakios: rt TAG n=COUNT first=+A last=+B ms part=K: frames...
 */
#define RT_N 256
#define RT_DEPTH 64
#define RT_MAX_DUMPS 160
struct rt_sample {
	volatile uint32_t seq;          /* odd while being written */
	uint32_t n;
	uint64_t at;
	uintptr_t frames[RT_DEPTH];
};
static struct rt_sample rt_ring[RT_N];
static volatile uint64_t rt_head;       /* samples written */
static bool rt_on;
static struct rt_sample rt_win[RT_N];   /* the dump's copy (one dump at a time) */
static volatile int rt_dumping;
static unsigned rt_dumps;

static thread_t
rt_find(uint64_t *last_cpu_total)
{
	thread_act_array_t threads;
	mach_msg_type_number_t count = 0;
	thread_t best = MACH_PORT_NULL;
	uint64_t best_cpu = 0;

	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
		return MACH_PORT_NULL;
	}
	for (mach_msg_type_number_t t = 0; t < count; t++) {
		thread_extended_info_data_t ext;
		mach_msg_type_number_t en = THREAD_EXTENDED_INFO_COUNT;
		bool keep = false;

		if (thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &en) == KERN_SUCCESS &&
		    strncmp(ext.pth_name, "com.apple.coreanim", 18) == 0 && ext.pth_user_time + ext.pth_system_time >= best_cpu) {
			if (best != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), best);
			best = threads[t];
			best_cpu = ext.pth_user_time + ext.pth_system_time;
			keep = true;
		}
		if (!keep) mach_port_deallocate(mach_task_self(), threads[t]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]));
	*last_cpu_total = best_cpu;
	return best;
}

static void *
rt_sampler(void *unused)
{
	mach_timebase_info_data_t tb;
	thread_time_constraint_policy_data_t tc;
	thread_t render = MACH_PORT_NULL;
	unsigned ticks = 0;

	(void)unused;
	pthread_setname_np("hakios.rtstack");
	mach_timebase_info(&tb);
	/* (realtime, as waitstack=metal's sampler: the render thread runs at 54 and a lesser sampler runs only once it stops) */
	tc.period = (uint32_t)(1000000ull * tb.denom / tb.numer);
	tc.computation = (uint32_t)(300000ull * tb.denom / tb.numer);
	tc.constraint = (uint32_t)(1000000ull * tb.denom / tb.numer);
	tc.preemptible = 1;
	if (thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc,
	    THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS) {
		say("hakios: waitstack=rt: the sampler could not be made realtime\n");
	}
	for (;;) {
		arm_thread_state64_t st;
		mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;

		usleep(1000);
		/* (not looked for in the same tick as a sample: no thread is stopped while the list is made) */
		if (render == MACH_PORT_NULL || ticks++ % 500 == 499) {
			uint64_t cpu = 0;
			const thread_t found = rt_find(&cpu);

			if (found != MACH_PORT_NULL) {
				if (render != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), render);
				render = found;
			}
			continue;
		}
		if (thread_suspend(render) != KERN_SUCCESS) {
			mach_port_deallocate(mach_task_self(), render);
			render = MACH_PORT_NULL;
			continue;
		}
		const uint64_t at = mach_absolute_time();

		if (thread_get_state(render, ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
			uintptr_t all[RT_DEPTH], fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
			unsigned n = 0;

			all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
			all[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st), ptrauth_key_return_address);
			for (int d = 0; d < 200 && n < RT_DEPTH && fp != 0 && (fp & 7) == 0; d++) {
				uint64_t frame[2];
				vm_size_t read = 0;

				if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame,
				    &read) != KERN_SUCCESS || read != sizeof(frame)) {
					break;
				}
				const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);

				if (ret != 0 && ret != all[n - 1]) {
					all[n++] = ret;
				}
				fp = (uintptr_t)frame[0];
			}
			thread_resume(render);
			struct rt_sample *slot = &rt_ring[rt_head % RT_N];

			slot->seq++;
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			slot->at = at;
			slot->n = n;
			memcpy(slot->frames, all, n * sizeof(all[0]));
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			slot->seq++;
			__atomic_store_n(&rt_head, rt_head + 1, __ATOMIC_RELEASE);
		} else {
			thread_resume(render);
		}
	}
	return NULL;
}

__attribute__((visibility("default"), used)) void
hakios_rt_dump(uint64_t start_mach, uint64_t end_mach, const char *tag)
{
	static mach_timebase_info_data_t tb;
	const uint64_t head = rt_on ? __atomic_load_n(&rt_head, __ATOMIC_ACQUIRE) : 0;
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);
	char line[1100];
	unsigned w = 0, distinct = 0, held = 0;
	static unsigned char done[RT_N];

	if (!rt_on || rt_dumps >= RT_MAX_DUMPS || __atomic_exchange_n(&rt_dumping, 1, __ATOMIC_ACQUIRE)) {
		return;
	}
	rt_dumps++;
	if (tb.denom == 0) mach_timebase_info(&tb);
	for (unsigned k = 0; k < RT_N && k < head; k++) {
		struct rt_sample *src = &rt_ring[k];
		const uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);

		held++;
		if (s1 & 1) continue;
		rt_win[w].at = src->at;
		rt_win[w].n = src->n > RT_DEPTH ? RT_DEPTH : src->n;
		memcpy(rt_win[w].frames, src->frames, sizeof(src->frames));
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (__atomic_load_n(&src->seq, __ATOMIC_ACQUIRE) != s1) continue;
		if (rt_win[w].at >= start_mach && rt_win[w].at <= end_mach) w++;
	}
	/* (the ring's slots are not in time order: oldest first by stamp, a small insertion sort) */
	for (unsigned i = 1; i < w; i++) {
		static struct rt_sample tmp;

		for (unsigned j = i; j > 0 && rt_win[j - 1].at > rt_win[j].at; j--) {
			tmp = rt_win[j - 1];
			rt_win[j - 1] = rt_win[j];
			rt_win[j] = tmp;
		}
	}
	memset(done, 0, sizeof(done));
	for (unsigned i = 0; i < w; i++) {
		if (!done[i]) distinct++;
		for (unsigned j = i + 1; j < w; j++) {
			if (!done[j] && rt_win[j].n == rt_win[i].n && memcmp(rt_win[j].frames, rt_win[i].frames, rt_win[i].n * sizeof(uintptr_t)) == 0) {
				done[j] = 2;    /* a repeat of a stack seen earlier: counted with it */
			}
		}
	}
	{
		int len = snprintf(line, sizeof(line), "hakios: rt %s window: %u samples, %u distinct stacks, ring held %u, frame %llu us\n",
		    tag, w, distinct, held, (unsigned long long)((end_mach - start_mach) * tb.numer / tb.denom / 1000));
		write(2, line, (size_t)len);
	}
	for (unsigned i = 0; i < w; i++) {
		unsigned count = 1, part = 0;
		uint64_t last = rt_win[i].at;
		size_t used;

		if (done[i] == 2) continue;
		for (unsigned j = i + 1; j < w; j++) {
			if (done[j] == 2 && rt_win[j].n == rt_win[i].n &&
			    memcmp(rt_win[j].frames, rt_win[i].frames, rt_win[i].n * sizeof(uintptr_t)) == 0) {
				count++;
				last = rt_win[j].at;
			}
		}
		for (unsigned from = 0; from < rt_win[i].n; part++) {
			used = (size_t)snprintf(line, sizeof(line), "hakios: rt %s n=%u first=+%lld last=+%lld ms part=%u:", tag, count,
			    (long long)(((int64_t)rt_win[i].at - (int64_t)start_mach) * (int64_t)tb.numer / (int64_t)tb.denom / 1000000),
			    (long long)(((int64_t)last - (int64_t)start_mach) * (int64_t)tb.numer / (int64_t)tb.denom / 1000000), part);
			used = ws_clamp(used, sizeof(line));
			while (from < rt_win[i].n && used < 960) {
				ws_frame(line + used, sizeof(line) - used - 2, rt_win[i].frames[from++], cache, cache_length);
				used = ws_clamp(strlen(line), sizeof(line) - 2);
			}
			line[used++] = '\n';
			write(2, line, used);
		}
	}
	__atomic_store_n(&rt_dumping, 0, __ATOMIC_RELEASE);
}

/*
 * Boot-arg waitstack=launch (waitstack_app=NAME, default Preferences): the main thread of that application, sampled every 2 ms
 * from its launch for the first 3 s, and for 1.5 s at each later activation (UIApplicationDidBecomeActiveNotification; the
 * first one, during the launch window, is not counted), at most 6 windows a process. init adds this library to the program
 * for the boot-arg alone (init/init.c configure_inject), so the image needs no WAITSTACK_APP=1 build. Each window is said
 * once, when it ends, in at most 96 lines: the samples by innermost frame and by their first four frames (a stack
 * signature: pc, lr and two return addresses), top 25 of each, the count of samples running or blocked in a trap
 * (mach_msg, another Mach trap, a BSD system call: the svc before the pc, x16 the trap number). Frames as waitstack=1's.
 * Running samples also by their owner: the first frame, walking up to 12 frame-pointer returns, whose image is not a
 * runtime one (libobjc, libswift*, libsystem_*, libdispatch, dyld, CoreFoundation, Foundation, libc++): top 30 owner
 * frames, then top 15 owner images by name ("waitlaunch owner" and "waitlaunch image" lines).
 */
#define WA_FIRST_MS 3000
#define WA_AGAIN_MS 1500
#define WA_WINDOWS 6
#define WA_LEAF_SLOTS 1024
#define WA_STACK_SLOTS 1024
#define WA_TOP 25
#define WA_PERIOD_US 2000
#define WA_WALK 12                              /* frame-pointer frames walked above pc and lr */
#define WA_CHAIN (2 + WA_WALK)
#define WA_OWNER_SLOTS 512
#define WA_OWNER_TOP 30
#define WA_IMAGE_SLOTS 64
#define WA_IMAGE_TOP 15
#define WA_NAME 40
#define WA_CACHE_SLOTS 1024
static char wa_name[64] = "Preferences";              /* (64, as init/init.c configure_inject takes it) */
static bool wa_armed, wa_request;               /* in a window; an activation asks for one (not while armed) */
static uint64_t wa_until;                       /* uptime ns the window ends */
static unsigned wa_windows;
static uint32_t wa_samples, wa_running, wa_mach_msg, wa_trap, wa_bsd, wa_lost;
static struct {
	uintptr_t pc;
	uint32_t count;
} wa_leaf[WA_LEAF_SLOTS];
static struct {
	uintptr_t frames[4];
	uint32_t count;
} wa_stack[WA_STACK_SLOTS];
static struct {
	uintptr_t pc;
	uint32_t count;
} wa_owner[WA_OWNER_SLOTS];
static struct {
	char name[WA_NAME];
	uint32_t count;
} wa_image[WA_IMAGE_SLOTS];
/* owner lookups by address, filled after the thread is resumed (dladdr takes dyld's lock: never while it is stopped) */
static struct {
	uintptr_t addr;
	bool used, runtime;
	char name[WA_NAME];
} wa_cache[WA_CACHE_SLOTS];

static const char *const wa_runtime[] = { "libobjc", "libswift", "libsystem_", "libdispatch", "libdyld", "dyld",
	"CoreFoundation", "Foundation", "libc++" };

/*
 * waitstack_app=NAME: the application waitstack=launch and waitstack=app/appfull are for (wa_name, default Preferences). Not
 * one of the programs this library already does something else in (backboardd, SpringBoard, audiomxd, containermanagerd):
 * hakios_init returns early for the application, which would leave those undone. True when waitstack=launch is a token.
 */
static bool
wa_args(const char *arguments)
{
	const char *a = strstr(arguments, "waitstack_app=");
	bool launch = false;

	for (const char *w = strstr(arguments, "waitstack=launch"); w != NULL && !launch; w = strstr(w + 16, "waitstack=launch")) {
		launch = (w == arguments || w[-1] == ' ') && (w[16] == ' ' || w[16] == 0);
	}
	if (a != NULL && (a == arguments || a[-1] == ' ')) {
		char name[sizeof(wa_name)];
		size_t i = 0;

		for (a += strlen("waitstack_app="); *a != 0 && *a != ' ' && i < sizeof(name) - 1; a++) {
			name[i++] = *a;
		}
		name[i] = 0;
		if (i != 0 && strcmp(name, "backboardd") != 0 && strcmp(name, "SpringBoard") != 0 && strcmp(name, "audiomxd") != 0 &&
		    strncmp(name, "containermanagerd", 17) != 0) {
			strlcpy(wa_name, name, sizeof(wa_name));
		}
	}
	return launch;
}

static void
wa_activated(__unused CFNotificationCenterRef center, __unused void *observer, __unused CFNotificationName notification,
    __unused const void *object, __unused CFDictionaryRef info)
{
	if (!wa_armed) {
		wa_request = true;
	}
}

static void
wa_leaf_add(uintptr_t pc)
{
	unsigned i = (unsigned)((pc >> 2) * 2654435761u % WA_LEAF_SLOTS);

	for (unsigned k = 0; k < WA_LEAF_SLOTS; k++, i = (i + 1) % WA_LEAF_SLOTS) {
		if (wa_leaf[i].count == 0 || wa_leaf[i].pc == pc) {
			wa_leaf[i].pc = pc;
			wa_leaf[i].count++;
			return;
		}
	}
	wa_lost++;
}

static void
wa_stack_add(const uintptr_t frames[4])
{
	uint64_t key = 1469598103934665603ull;
	unsigned i;

	for (unsigned f = 0; f < 4; f++) {
		key = (key ^ frames[f]) * 1099511628211ull;
	}
	i = (unsigned)(key % WA_STACK_SLOTS);
	for (unsigned k = 0; k < WA_STACK_SLOTS; k++, i = (i + 1) % WA_STACK_SLOTS) {
		if (wa_stack[i].count == 0 || memcmp(wa_stack[i].frames, frames, sizeof(wa_stack[i].frames)) == 0) {
			memcpy(wa_stack[i].frames, frames, sizeof(wa_stack[i].frames));
			wa_stack[i].count++;
			return;
		}
	}
	wa_lost++;
}

/*
 * The image of an address (basename of dladdr's path, cached by address) and whether it is a runtime one. An address dladdr
 * does not place is not runtime, named "?". Called only after the thread is resumed.
 */
static bool
wa_lookup(uintptr_t addr, char name[WA_NAME])
{
	unsigned i = (unsigned)((addr >> 2) * 2654435761u % WA_CACHE_SLOTS);
	Dl_info info;
	bool runtime = false;

	for (unsigned k = 0; k < WA_CACHE_SLOTS && wa_cache[i].used; k++, i = (i + 1) % WA_CACHE_SLOTS) {
		if (wa_cache[i].addr == addr) {
			strlcpy(name, wa_cache[i].name, WA_NAME);
			return wa_cache[i].runtime;
		}
	}
	if (dladdr((const void *)addr, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		strlcpy(name, base != NULL ? base + 1 : info.dli_fname, WA_NAME);
	} else {
		strlcpy(name, "?", WA_NAME);
	}
	for (unsigned r = 0; r < sizeof(wa_runtime) / sizeof(wa_runtime[0]); r++) {
		if (strncmp(name, wa_runtime[r], strlen(wa_runtime[r])) == 0) {
			runtime = true;
		}
	}
	if (!wa_cache[i].used) {                /* (a full cache: looked up again next time, not stored) */
		wa_cache[i].used = true;
		wa_cache[i].addr = addr;
		wa_cache[i].runtime = runtime;
		strlcpy(wa_cache[i].name, name, WA_NAME);
	}
	return runtime;
}

/* a running sample's owner: the first of its frames whose image is not a runtime one, counted by address and by image */
static void
wa_owner_add(const uintptr_t frames[WA_CHAIN], unsigned n)
{
	char name[WA_NAME];

	for (unsigned f = 0; f < n; f++) {
		unsigned i = (unsigned)((frames[f] >> 2) * 2654435761u % WA_OWNER_SLOTS);

		if (wa_lookup(frames[f], name)) {
			continue;
		}
		for (unsigned k = 0; k < WA_OWNER_SLOTS; k++, i = (i + 1) % WA_OWNER_SLOTS) {
			if (wa_owner[i].count == 0 || wa_owner[i].pc == frames[f]) {
				wa_owner[i].pc = frames[f];
				wa_owner[i].count++;
				break;
			}
			if (k == WA_OWNER_SLOTS - 1) {
				wa_lost++;
			}
		}
		for (unsigned j = 0; j < WA_IMAGE_SLOTS; j++) {
			if (wa_image[j].count == 0 || strcmp(wa_image[j].name, name) == 0) {
				strlcpy(wa_image[j].name, name, WA_NAME);
				wa_image[j].count++;
				return;
			}
		}
		wa_lost++;
		return;
	}
}

/* one sample of the main thread: stopped, its pc, lr and the first two return addresses read, and what it is in, resumed */
static void
wa_sample(void)
{
	arm_thread_state64_t st;
	mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;
	uintptr_t frames[WA_CHAIN] = { 0 };         /* pc, lr, then the return addresses of up to WA_WALK frame-pointer frames */
	unsigned n = 0;
	int kind = 0;                               /* 0 running, 1 mach_msg, 2 another Mach trap, 3 a BSD system call */

	if (thread_suspend(ws_main) != KERN_SUCCESS) {
		return;
	}
	if (thread_get_state(ws_main, ARM_THREAD_STATE64, (thread_state_t)&st, &sn) == KERN_SUCCESS) {
		const uintptr_t pc = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
		uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
		uint32_t insn = 0;
		vm_size_t read = 0;

		frames[n++] = pc;
		frames[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st), ptrauth_key_return_address);
		/* (the main thread's stack is read where it lies, between its bounds: it is stopped) */
		for (int d = 0; d < WA_WALK && n < WA_CHAIN && fp != 0 && (fp & 7) == 0 && fp >= ws_main_lo && fp + 16 <= ws_main_hi; d++) {
			uint64_t frame[2];

			memcpy(frame, (const void *)fp, sizeof(frame));
			if (frame[1] != 0) {
				frames[n++] = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);
			}
			if ((uintptr_t)frame[0] <= fp) {
				break;                  /* (a caller's frame lies above its callee's: a loop or a bad link ends the walk) */
			}
			fp = (uintptr_t)frame[0];
		}
		if (vm_read_overwrite(mach_task_self(), (vm_address_t)(pc - 4), 4, (vm_address_t)(uintptr_t)&insn, &read) == KERN_SUCCESS &&
		    read == 4 && insn == 0xd4001001u) {
			const int64_t trap = (int64_t)st.__x[16];

			/* (Mach traps negative: mach_msg_trap -31, mach_msg_overwrite_trap -32, mach_msg2_trap -47, osfmk/kern/syscall_sw.c) */
			kind = trap == -31 || trap == -32 || trap == -47 ? 1 : trap < 0 ? 2 : 3;
		}
	}
	thread_resume(ws_main);
	if (n == 0) {
		return;
	}
	wa_samples++;
	if (kind == 0) {
		wa_running++;
	} else {
		if (kind == 1) {
			wa_mach_msg++;
		} else if (kind == 2) {
			wa_trap++;
		} else {
			wa_bsd++;
		}
	}
	wa_leaf_add(frames[0]);
	wa_stack_add(frames);
	if (kind == 0) {
		wa_owner_add(frames, n);
	}
}

/* the window's line, then its top 25 innermost frames and top 25 stack signatures, and the tables cleared */
static void
wa_say(uintptr_t cache, size_t cache_length)
{
	char line[480];
	size_t used;

	snprintf(line, sizeof(line), "hakios: waitstack=launch: %s window %u of %u: %u samples at 2 ms, %u running, %u blocked "
	    "(mach_msg %u, other Mach trap %u, BSD call %u), %u past the tables\n", wa_name, wa_windows, WA_WINDOWS,
	    wa_samples, wa_running, wa_mach_msg + wa_trap + wa_bsd, wa_mach_msg, wa_trap, wa_bsd, wa_lost);
	write(2, line, strlen(line));
	for (unsigned said = 0; said < WA_TOP; said++) {
		unsigned best = WA_LEAF_SLOTS;

		for (unsigned i = 0; i < WA_LEAF_SLOTS; i++) {
			if (wa_leaf[i].count != 0 && (best == WA_LEAF_SLOTS || wa_leaf[i].count > wa_leaf[best].count)) best = i;
		}
		if (best == WA_LEAF_SLOTS) break;
		used = (size_t)snprintf(line, sizeof(line), "hakios: waitlaunch leaf %u:", wa_leaf[best].count);
		ws_frame(line + used, sizeof(line) - used, wa_leaf[best].pc, cache, cache_length);
		used += strlen(line + used);
		line[used++] = '\n';
		write(2, line, used);
		wa_leaf[best].count = 0;
	}
	for (unsigned said = 0; said < WA_TOP; said++) {
		unsigned best = WA_STACK_SLOTS;

		for (unsigned i = 0; i < WA_STACK_SLOTS; i++) {
			if (wa_stack[i].count != 0 && (best == WA_STACK_SLOTS || wa_stack[i].count > wa_stack[best].count)) best = i;
		}
		if (best == WA_STACK_SLOTS) break;
		used = (size_t)snprintf(line, sizeof(line), "hakios: waitlaunch stack %u:", wa_stack[best].count);
		for (unsigned f = 0; f < 4 && wa_stack[best].frames[f] != 0; f++) {
			ws_frame(line + used, sizeof(line) - used, wa_stack[best].frames[f], cache, cache_length);
			used += strlen(line + used);
		}
		line[used++] = '\n';
		write(2, line, used);
		wa_stack[best].count = 0;
	}
	for (unsigned said = 0; said < WA_OWNER_TOP; said++) {
		unsigned best = WA_OWNER_SLOTS;

		for (unsigned i = 0; i < WA_OWNER_SLOTS; i++) {
			if (wa_owner[i].count != 0 && (best == WA_OWNER_SLOTS || wa_owner[i].count > wa_owner[best].count)) best = i;
		}
		if (best == WA_OWNER_SLOTS) break;
		used = (size_t)snprintf(line, sizeof(line), "hakios: waitlaunch owner %u:", wa_owner[best].count);
		ws_frame(line + used, sizeof(line) - used, wa_owner[best].pc, cache, cache_length);
		used += strlen(line + used);
		line[used++] = '\n';
		write(2, line, used);
		wa_owner[best].count = 0;
	}
	for (unsigned said = 0; said < WA_IMAGE_TOP; said++) {
		unsigned best = WA_IMAGE_SLOTS;

		for (unsigned i = 0; i < WA_IMAGE_SLOTS; i++) {
			if (wa_image[i].count != 0 && (best == WA_IMAGE_SLOTS || wa_image[i].count > wa_image[best].count)) best = i;
		}
		if (best == WA_IMAGE_SLOTS) break;
		used = (size_t)snprintf(line, sizeof(line), "hakios: waitlaunch image %u: %s\n", wa_image[best].count, wa_image[best].name);
		write(2, line, used);
		wa_image[best].count = 0;
	}
	memset(wa_leaf, 0, sizeof(wa_leaf));
	memset(wa_stack, 0, sizeof(wa_stack));
	memset(wa_owner, 0, sizeof(wa_owner));
	memset(wa_image, 0, sizeof(wa_image));
	wa_samples = wa_running = wa_mach_msg = wa_trap = wa_bsd = wa_lost = 0;
}

static void *
wa_sampler(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);

	(void)unused;
	pthread_setname_np("hakios.waitlaunch");
	for (;;) {
		if (wa_armed) {
			usleep(WA_PERIOD_US);
			if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= wa_until) {
				wa_armed = false;
				wa_say(cache, cache_length);
			} else {
				wa_sample();
			}
		} else if (wa_request && wa_windows < WA_WINDOWS) {
			wa_request = false;
			wa_windows++;
			wa_until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + WA_AGAIN_MS * 1000000ull;
			wa_armed = true;
		} else if (wa_windows >= WA_WINDOWS) {
			return NULL;                    /* (all windows said: the thread is done) */
		} else {
			usleep(WA_PERIOD_US * 5);
		}
	}
}

/* waitstack=launch in this program (called from the constructor, on the main thread) */
static void
wa_start(const char *name)
{
	const pthread_t me = pthread_self();
	pthread_t thread;
	const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console >= 0) {                     /* (an application's stderr goes nowhere: its lines to the console) */
		dup2(console, 2);
		close(console);
	}
	ws_main = mach_thread_self();
	ws_main_hi = (uintptr_t)pthread_get_stackaddr_np(me);
	ws_main_lo = ws_main_hi - pthread_get_stacksize_np(me);
	wa_windows = 1;
	wa_until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + WA_FIRST_MS * 1000000ull;
	wa_armed = true;
	CFNotificationCenterAddObserver(CFNotificationCenterGetLocalCenter(), NULL, wa_activated,
	    CFSTR("UIApplicationDidBecomeActiveNotification"), NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
	if (pthread_create(&thread, NULL, wa_sampler, NULL) == 0) {
		pthread_detach(thread);
	}
	say("hakios: waitstack=launch: %s's main thread sampled every 2 ms for %u ms from launch, %u ms at each activation (%u windows)\n",
	    name, WA_FIRST_MS, WA_AGAIN_MS, WA_WINDOWS);
}

static void
wait_stack_start(const char *arguments)
{
	pthread_t thread;

	ws_metal_on = strstr(arguments, "waitstack=metal") != NULL;
	if (strstr(arguments, "waitstack=rt") != NULL && !rt_on) {
		rt_on = true;
		if (pthread_create(&thread, NULL, rt_sampler, NULL) == 0) {
			pthread_detach(thread);
		}
		say("hakios: waitstack=rt: the render thread sampled every 1 ms; hakios_rt_dump says a long frame's stacks\n");
	}
	if (strstr(arguments, "waitstack=1") == NULL && !ws_metal_on) {
		return;
	}
	ws_main = mach_thread_self();   /* (called from the constructor, on the main thread) */
	if (pthread_create(&thread, NULL, ws_sampler, NULL) == 0) {
		pthread_detach(thread);
	}
	say("hakios: waitstack=1: the stacks of the busy threads sampled every 2 ms, said every 5 s\n");
}

/*
 * Boot-arg ca_warm_bg=1: the window server's shader warm-up off its main thread. CoreAnimation's renderer, made inside
 * +[CAWindowServer serverWithOptions:] (AccelServer::renderer()), warms its Metal pipelines up:
 * CA::OGL::MetalContext::warmup_shaders queues them on its pipeline queue and waits for them all (dispatch_barrier_sync),
 * and only after that does backboardd's StartWindowServer let other processes see the displays. On an iPhone that is
 * milliseconds; here, on the first boot after the Metal plug-in's compiler has changed (its stage cache holds nothing
 * of this build), it translated CoreAnimation's two uber shaders, 14 s each, and every process that asked
 * +[CADisplay displays] meanwhile was refused and then aborted in query_displays. The warm-up is a virtual function
 * whose base does nothing, and the pipelines it asks for are built on the pipeline queue as CoreAnimation builds any
 * other asynchronously: a thread of its own waits for them as well as the main thread did. Left alone when the slot does
 * not hold this build's function. (The addresses are this cache's iOS 27.2: __ZTVN2CA3OGL12MetalContextE and
 * __ZN2CA3OGL12MetalContext14warmup_shadersEb in the symbols of ours.)
 */
#define VT27_METAL_CONTEXT      0x1e224df10UL   /* vtable for CA::OGL::MetalContext */
#define VT27_WARMUP_SLOT        0xf0            /* its warmup_shaders(bool) */
#define CA27_WARMUP_SHADERS     0x1845d5db8UL   /* CA::OGL::MetalContext::warmup_shaders(bool) */
#define CA27_WARMUP_DIVERSITY   0x59b           /* the slot's signature: key IA, its address blended with this */

static void (*warmup_original)(void *context, bool flag);

static void
warmup_in_the_background(void *context, bool flag)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("hakios.ca-warmup",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	});
	say("hakios: CoreAnimation's shader warm-up goes on off the window server's main thread\n");
	dispatch_async(queue, ^{
		const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

		warmup_original(context, flag);
		say("hakios: CoreAnimation's shader warm-up done in %.2f s\n",
		    (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9);
	});
}

static void
warmup_off_the_main_thread(uintptr_t cache, size_t cache_length)
{
	uintptr_t *entry = (uintptr_t *)(VT27_METAL_CONTEXT + 0x10 + VT27_WARMUP_SLOT + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	uintptr_t found;

	if ((uintptr_t)entry < cache || (uintptr_t)entry + sizeof(*entry) > cache + cache_length) {
		say("hakios: CoreAnimation's warm-up: the table is not in this cache; left alone\n");
		return;
	}
	found = (uintptr_t)ptrauth_strip((void *)*entry, ptrauth_key_asia);
	if (found != CA27_WARMUP_SHADERS + slide) {
		say("hakios: CoreAnimation's warm-up: found %#lx, expected %#lx; left alone\n", found - slide, CA27_WARMUP_SHADERS);
		return;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios: CoreAnimation's warm-up: the table cannot be made writable; left alone\n");
		return;
	}
	warmup_original = (void (*)(void *, bool))ptrauth_sign_unauthenticated((void *)found, ptrauth_key_function_pointer, 0);
	*entry = (uintptr_t)ptrauth_sign_unauthenticated(ptrauth_strip((void *)&warmup_in_the_background, ptrauth_key_function_pointer),
	    ptrauth_key_asia, ptrauth_blend_discriminator(entry, CA27_WARMUP_DIVERSITY));
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
}

/*
 * Boot-arg waitstack=audio: where audiomxd's busy thread spins. Seen on the phone (logs/160246-run.log): audiomxd runs
 * one fixed-priority thread (pri 60) flat out, 1.8 s of every 5 s on the big cores and then, held to the little ones
 * by amp's rt_cap guard, 2.8 s of every 5 s for the rest of the run; the audio plug-in is called not at all meanwhile,
 * and audiomxd sometimes ends on CoreMedia's FigXPC server timeout. Which code spins is what this finds out.
 *
 * libhakios.dylib is put into audiomxd (etc/inject.conf; root26-darwin.sh WAITSTACK_AUDIO, on by default; audio_sampler_start says how to turn it off) and there
 * does nothing but this, in a thread of its own: every five seconds it reads each thread's processor time
 * (thread_info THREAD_BASIC_INFO on task_threads(mach_task_self())), and a thread that used over a second since the
 * last look (up to AU_HOT_MAX of them, the busiest) is sampled for two seconds, every 3 ms: stopped, its registers and
 * frame-pointer chain read through vm_read_overwrite (no lock, no malloc -- a stopped thread may hold either), started.
 * The stacks are aggregated by their frames in static tables while the thread runs on; the lines are said afterwards,
 * with no thread stopped (dladdr takes dyld's lock). At most AU_EPISODES episodes a boot, each at most about 40 lines.
 * The sampler itself is an ordinary timesharing thread, not a fixed-priority one, so that amp's FIX accounting and the
 * rt_cap guard do not take it for the thing they look for; the spinner, held to the E cores, leaves the others free for
 * it, and thread_suspend works on a thread wherever it runs.
 *
 * Lines (to /dev/console when the daemon may open it, else stderr):
 *   hakios: audiomxd: episode E thread T tid X [NAME] queue "LABEL" pri CUR base BASE max MAX policy P cpu D ms in 5 s
 *       S samples (K of them with the pc just after a system call: waiting or blocked in the kernel, the rest in user code)
 *   hakios: audiostack T S N/S K|U: the stack of rank S of thread T, seen N times of S (K: in a system call, U: user code)
 *   hakios: sbstack T S 0: FRAME FRAME ...   innermost first: an unslid address of the shared cache, or IMAGE+OFFSET
 * T is EPISODE*10 + the thread's number in the episode (0..2), the key that ties the lines of one stack together.
 * The sbstack line is the format of davinci-data/tools/dscsym.py: `python3 -I dscsym.py LOG` names every frame.
 */
#define AU_PERIOD_US    5000000u        /* between looks at the threads' processor time */
#define AU_HOT_US       1000000u        /* a thread with more than this in one period is sampled */
#define AU_SAMPLE_NS    2000000000ull   /* how long one episode samples */
#define AU_TICK_US      3000u           /* between samples */
#define AU_HOT_MAX      3
#define AU_EPISODES     6               /* episodes a boot */
#define AU_THREADS      128
#define AU_DEPTH        32
#define AU_SLOTS        96              /* distinct stacks kept per hot thread */
#define AU_TOP          4               /* stacks said per thread */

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

/* the lines of audiomxd's parts of this library to /dev/console when the daemon may open it (else they stay on stderr) */
static void
au_console(void)
{
	static bool tried;

	if (!tried) {
		const int console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);

		tried = true;
		if (console >= 0) {
			au_out = console;
		}
	}
}

static struct {
	uint64_t key;
	uint32_t count, kernel;
	unsigned n;
	uintptr_t f[AU_DEPTH];
} au_seen[AU_HOT_MAX][AU_SLOTS];
static struct {
	mach_port_t port;
	uint64_t cpu_us;
	unsigned epoch;
} au_prev[AU_THREADS];

static uint64_t
au_cpu_us(const thread_basic_info_data_t *basic)
{
	return (uint64_t)basic->user_time.seconds * 1000000 + basic->user_time.microseconds +
	    (uint64_t)basic->system_time.seconds * 1000000 + basic->system_time.microseconds;
}

/* A C string of another thread's making (a queue's label) read through the kernel, so that a bad pointer is an error and
 * not a fault: up to size - 1 characters, never across a page it did not check. */
static bool
au_cstr(uintptr_t address, char *out, size_t size)
{
	size_t used = 0;

	out[0] = 0;
	while (used + 1 < size) {
		const size_t room = 16 - (address & 15);
		vm_size_t got = 0;
		char chunk[16];

		if (address < 4096 || vm_read_overwrite(mach_task_self(), (vm_address_t)address, room, (vm_address_t)(uintptr_t)chunk, &got) != KERN_SUCCESS || got != room) {
			break;
		}
		for (size_t i = 0; i < room && used + 1 < size; i++) {
			if (chunk[i] == 0) {
				out[used] = 0;
				return used != 0;
			}
			out[used++] = (chunk[i] >= 32 && chunk[i] < 127 && chunk[i] != '"') ? chunk[i] : '?';
		}
		address += room;
	}
	out[used] = 0;
	return used != 0;
}

/* The dispatch queue a thread is running a block of, by label: THREAD_IDENTIFIER_INFO's dispatch_qaddr is the thread's
 * TSD slot that holds the current queue; the queue is read as dispatch_queue_get_label reads it (checked readable first). */
static void
au_queue(thread_act_t thread, char *out, size_t size)
{
	thread_identifier_info_data_t id;
	mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
	uintptr_t queue = 0;
	uint8_t probe[0x60];
	vm_size_t got = 0;

	strlcpy(out, "-", size);
	if (thread_info(thread, THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &n) != KERN_SUCCESS || id.dispatch_qaddr == 0) {
		return;
	}
	if (vm_read_overwrite(mach_task_self(), (vm_address_t)id.dispatch_qaddr, sizeof(queue), (vm_address_t)(uintptr_t)&queue, &got) != KERN_SUCCESS ||
	    got != sizeof(queue) || queue < 4096 || (queue & 7) != 0) {
		return;
	}
	if (vm_read_overwrite(mach_task_self(), (vm_address_t)queue, sizeof(probe), (vm_address_t)(uintptr_t)probe, &got) != KERN_SUCCESS || got != sizeof(probe)) {
		return;
	}
	if (!au_cstr((uintptr_t)dispatch_queue_get_label((dispatch_queue_t)queue), out, size)) {
		strlcpy(out, "-", size);
	}
}

/* One sample of a stopped thread: pc, lr and the frame-pointer chain, innermost first (as waitstack's); *kernel says the
 * instruction before the pc is the system call (svc #0x80): the thread is in, or has just returned to, the kernel. */
static unsigned
au_walk(thread_act_t thread, uintptr_t *frames, bool *kernel)
{
	arm_thread_state64_t st;
	mach_msg_type_number_t sn = ARM_THREAD_STATE64_COUNT;
	uintptr_t fp, pc;
	uint32_t before = 0;
	vm_size_t read = 0;
	unsigned n = 0;

	*kernel = false;
	if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&st, &sn) != KERN_SUCCESS) {
		return 0;
	}
	pc = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_pc(st), ptrauth_key_function_pointer);
	fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
	frames[n++] = pc;
	frames[n++] = (uintptr_t)ptrauth_strip((void *)__darwin_arm_thread_state64_get_lr(st), ptrauth_key_return_address);
	if (pc > 4 && vm_read_overwrite(mach_task_self(), (vm_address_t)(pc - 4), 4, (vm_address_t)(uintptr_t)&before, &read) == KERN_SUCCESS &&
	    read == 4 && before == 0xd4001001u) {
		*kernel = true;
	}
	for (int d = 0; d < 100 && n < AU_DEPTH && fp != 0 && (fp & 7) == 0; d++) {
		uint64_t frame[2];

		if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)(uintptr_t)frame, &read) != KERN_SUCCESS || read != sizeof(frame)) {
			break;
		}
		const uintptr_t ret = (uintptr_t)ptrauth_strip((void *)(uintptr_t)frame[1], ptrauth_key_return_address);

		if (ret != 0 && ret != frames[n - 1]) {
			frames[n++] = ret;
		}
		fp = (uintptr_t)frame[0];
	}
	return n;
}

static void
au_episode(const thread_act_t *hot, const uint64_t *delta_us, unsigned nhot, unsigned episode, uintptr_t cache, size_t cache_length)
{
	uint32_t samples[AU_HOT_MAX] = { 0 }, kernel[AU_HOT_MAX] = { 0 }, lost[AU_HOT_MAX] = { 0 };
	char queue[AU_HOT_MAX][64];
	const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	memset(au_seen, 0, sizeof(au_seen));
	for (unsigned h = 0; h < nhot; h++) {
		au_queue(hot[h], queue[h], sizeof(queue[h]));
	}
	while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < AU_SAMPLE_NS) {
		usleep(AU_TICK_US);
		for (unsigned h = 0; h < nhot; h++) {
			uintptr_t frames[AU_DEPTH] = { 0 };
			unsigned n = 0, i, k = 0;
			bool in_kernel = false;
			uint64_t key = 1469598103934665603ull;

			/* (stopped: only mach traps, and arithmetic on static tables, until it is started again) */
			if (thread_suspend(hot[h]) != KERN_SUCCESS) {
				continue;
			}
			n = au_walk(hot[h], frames, &in_kernel);
			thread_resume(hot[h]);
			if (n == 0) {
				continue;
			}
			for (i = 0; i < n; i++) {
				key = (key ^ frames[i]) * 1099511628211ull;
			}
			key = (key ^ (in_kernel ? 'K' : 'U')) * 1099511628211ull;
			samples[h]++;
			kernel[h] += in_kernel;
			i = (unsigned)(key % AU_SLOTS);
			while (k < AU_SLOTS && au_seen[h][i].count != 0 && au_seen[h][i].key != key) {
				i = (i + 1) % AU_SLOTS;
				k++;
			}
			if (k == AU_SLOTS) {
				lost[h]++;
				continue;
			}
			if (au_seen[h][i].count == 0) {
				au_seen[h][i].key = key;
				au_seen[h][i].kernel = in_kernel;
				au_seen[h][i].n = n;
				memcpy(au_seen[h][i].f, frames, n * sizeof(frames[0]));
			}
			au_seen[h][i].count++;
		}
	}
	/* said now, with every thread running: dladdr takes dyld's lock, and the writes may block */
	for (unsigned h = 0; h < nhot; h++) {
		thread_basic_info_data_t basic;
		thread_extended_info_data_t ext;
		thread_identifier_info_data_t ident;
		mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT, en = THREAD_EXTENDED_INFO_COUNT, in = THREAD_IDENTIFIER_INFO_COUNT;
		const unsigned id = episode * 10 + h;

		memset(&ext, 0, sizeof(ext));
		memset(&basic, 0, sizeof(basic));
		memset(&ident, 0, sizeof(ident));
		/* (the kernel's thread id, as the kernel's own lines and spindump give it: what ties this thread to amp's
		 * FIX and rt_cap lines) */
		(void)thread_info(hot[h], THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &in);
		(void)thread_info(hot[h], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &en);
		(void)thread_info(hot[h], THREAD_BASIC_INFO, (thread_info_t)&basic, &bn);
		ext.pth_name[sizeof(ext.pth_name) - 1] = 0;
		au_say("hakios: audiomxd: episode %u thread %u tid %llu [%s] queue \"%s\" pri %d base %d max %d policy %d cpu %llu ms in 5 s "
		    "%u samples (%u in a system call, %u stacks past %u)\n", episode, id, (unsigned long long)ident.thread_id, ext.pth_name[0] != 0 ? ext.pth_name : "-",
		    queue[h], ext.pth_curpri, ext.pth_priority, ext.pth_maxpriority, basic.policy,
		    (unsigned long long)(delta_us[h] / 1000), samples[h], kernel[h], lost[h], AU_SLOTS);
		for (unsigned rank = 0; rank < AU_TOP; rank++) {
			unsigned best = AU_SLOTS;
			char line[1000];
			size_t used;

			for (unsigned i = 0; i < AU_SLOTS; i++) {
				if (au_seen[h][i].count != 0 && (best == AU_SLOTS || au_seen[h][i].count > au_seen[h][best].count)) {
					best = i;
				}
			}
			if (best == AU_SLOTS) {
				break;
			}
			au_say("hakios: audiostack %u %u %u/%u %c\n", id, rank, au_seen[h][best].count, samples[h],
			    au_seen[h][best].kernel ? 'K' : 'U');
			used = (size_t)snprintf(line, sizeof(line), "hakios: sbstack %u %u 0:", id, rank);
			for (unsigned i = 0; i < au_seen[h][best].n && used < 900; i++) {
				ws_frame(line + used, sizeof(line) - used - 2, au_seen[h][best].f[i], cache, cache_length);
				used = strlen(line);
			}
			line[used++] = '\n';
			write(au_out, line, used);
			au_seen[h][best].count = 0;
		}
	}
}

static void *
au_sampler(void *unused)
{
	size_t cache_length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&cache_length);
	struct sched_param sp = { .sched_priority = 47 };
	unsigned epoch = 0, episodes = 0;
	bool first = true;

	(void)unused;
	pthread_setname_np("hakios.audiostack");
	(void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
	while (episodes < AU_EPISODES) {
		thread_act_array_t threads = NULL;
		mach_msg_type_number_t count = 0;
		const thread_t self = mach_thread_self();
		thread_act_t hot[AU_HOT_MAX];
		uint64_t delta[AU_HOT_MAX];
		unsigned nhot = 0;

		usleep(AU_PERIOD_US);
		epoch++;
		if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
			mach_port_deallocate(mach_task_self(), self);
			continue;
		}
		for (mach_msg_type_number_t t = 0; t < count; t++) {
			thread_basic_info_data_t basic;
			mach_msg_type_number_t bn = THREAD_BASIC_INFO_COUNT;
			unsigned slot, free_slot = AU_THREADS;
			uint64_t cpu, was = 0;
			bool keep = false;

			if (threads[t] != self && thread_info(threads[t], THREAD_BASIC_INFO, (thread_info_t)&basic, &bn) == KERN_SUCCESS) {
				cpu = au_cpu_us(&basic);
				for (slot = 0; slot < AU_THREADS && au_prev[slot].port != threads[t]; slot++) {
					if (free_slot == AU_THREADS && (au_prev[slot].port == 0 || au_prev[slot].epoch + 1 < epoch)) {
						free_slot = slot;
					}
				}
				if (slot < AU_THREADS && au_prev[slot].cpu_us <= cpu) {
					was = au_prev[slot].cpu_us;
				} else if (slot < AU_THREADS) {
					/* (less than last time: the port name is now another thread's, the old one gone and its
					 * name reused -- a fresh baseline, not hot this time; without this was stayed 0 and the
					 * new thread's whole life counted as one period) */
					was = cpu;
				} else if (slot == AU_THREADS && free_slot != AU_THREADS) {
					slot = free_slot;
					au_prev[slot].port = threads[t];
					was = cpu;      /* (no baseline yet: not hot this time) */
				} else if (slot == AU_THREADS) {
					was = cpu;
				}
				if (slot < AU_THREADS) {
					au_prev[slot].cpu_us = cpu;
					au_prev[slot].epoch = epoch;
				}
				if (!first && cpu - was > AU_HOT_US) {
					/* kept, among the AU_HOT_MAX busiest */
					unsigned at = AU_HOT_MAX;

					if (nhot < AU_HOT_MAX) {
						at = nhot++;
					} else {
						unsigned least = 0;

						for (unsigned i = 1; i < nhot; i++) {
							if (delta[i] < delta[least]) least = i;
						}
						if (delta[least] < cpu - was) {
							mach_port_deallocate(mach_task_self(), hot[least]);
							at = least;
						}
					}
					if (at < AU_HOT_MAX) {
						hot[at] = threads[t];
						delta[at] = cpu - was;
						keep = true;
					}
				}
			}
			if (!keep) {
				mach_port_deallocate(mach_task_self(), threads[t]);
			}
		}
		vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)threads, count * sizeof(thread_t));
		mach_port_deallocate(mach_task_self(), self);
		first = false;
		if (nhot != 0) {
			episodes++;
			au_episode(hot, delta, nhot, episodes, cache, cache_length);
			for (unsigned i = 0; i < nhot; i++) {
				mach_port_deallocate(mach_task_self(), hot[i]);
			}
			/* (the busy thread's time during the episode must not count as the next look's: baselines taken afresh) */
			first = true;
		}
	}
	au_say("hakios: audiomxd: %u episodes sampled, no more this boot\n", AU_EPISODES);
	return NULL;
}

static void
audio_sampler_start(void)
{
	pthread_t thread;
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	/*
	 * Boot-arg audiosample=0: audiomxd's sampler (the waitstack=audio of the comment above) off. Default on, in an image made
	 * with WAITSTACK_AUDIO (root26-darwin.sh, on unless =0): audiomxd's threads over a second of processor time in 5 s are
	 * sampled for 2 s, at most six times a boot, and their stacks said as "hakios: audiostack" and "hakios: sbstack" lines
	 * (dscsym.py names the frames). Idle otherwise: a thread_info per thread every 5 s. (The daemon's sandbox may refuse
	 * kern.bootargs, as Settings' does: then the sampler runs.)
	 */
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "audiosample=0") != NULL) {
		return;
	}
	/* (opened only now: with audiosample=0 the daemon keeps no descriptor of ours, unless audio_clock_patch() said something) */
	au_console();
	if (pthread_create(&thread, NULL, au_sampler, NULL) == 0) {
		pthread_detach(thread);
		au_say("hakios: waitstack=audio: audiomxd's threads with over %u ms of processor time in 5 s are sampled for 2 s (at most %u times)\n",
		    AU_HOT_US / 1000, AU_EPISODES);
	}
}

/*
 * Boot-arg audio_clock=0: audiomxd's CoreAudio host clock left as Apple wrote it. Default on, whenever libhakios.dylib is in audiomxd
 * (root26-darwin.sh WAITSTACK_AUDIO, on unless =0) and the counter is not Apple's 24 MHz.
 *
 * iOS 27's CoreAudio, the HAL that runs in audiomxd, takes mach_absolute_time() for a 24 MHz counter: it turns ticks into
 * nanoseconds as ticks * 125 / 3 and back as ns * 3 / 125, and the I/O clock's ticks per frame is 24000000.0 / rate (544.2176870748299
 * = 24000 / 44.1 when there is no clock). This phone's counter is 19.2 MHz (mach_timebase_info 625/12), so every sleep of the I/O
 * thread is 0.8 of what it should be and the speaker is fed about 87% of its cycles: audio frames filled with silence, a stutter
 * (logs/223150-run.log: 817 cycles of 938 in 5 s at 256 frames). audio_clock.h says which instructions and constants those are
 * (CoreAudio, AudioToolbox, AudioToolboxCore, caulk: the HAL and its I/O loop; other images the audio server loads keep the same
 * arithmetic in a few places, not changed yet: libEmbeddedSystemAUs 8, AVFAudio 14, AudioSessionServer 4, AudioSession 3,
 * AudioDSPGraph 2, SpatialAudioServices 1) and how they are found, by their instructions and not by address: the shared cache is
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
 * Lines (to /dev/console when the daemon may open it):
 *   hakios: audiomxd: CoreAudio host clock: CoreAudio N/M sites, AudioToolbox N/M, AudioToolboxCore N/M, caulk N/M, doubles K/E (timebase 625/12, host clock 19200000 Hz)
 *       N the sites written, M the sites there are in the build this was written for (29 = 27 + 2, 54 = 53 + 1, 2, 0); K of the
 *       E = 8 doubles. Every image is looked at first, and nothing at all is written unless each holds exactly those counts: a
 *       count that differs is said on a line of its own, "IMAGE: found F ticks->ns sites ...; expected ...", then "not the build
 *       this was checked against, nothing written". A write that fails (a page not opened or not put back) is said as
 *       "IMAGE: P pages, ..." and that site is put back, whole.
 *   hakios: audiomxd: CoreAudio host clock: vm_protect(PAGE, ...): KERN_RETURN (text)   (what failed, with its kern_return_t)
 *   hakios: audiomxd: CoreAudio host clock: audio_clock=0 ... / timebase N/M is not the one ... / IMAGE: not in this process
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
		au_say("hakios: audiomxd: CoreAudio host clock: vm_protect(%#lx, rw- copy): %d (%s)\n", (unsigned long)page, kr,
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
		au_say("hakios: audiomxd: CoreAudio host clock: vm_protect(%#lx, back to %#x): %d (%s): left readable and writable, "
		    "not executable\n", (unsigned long)page, state->prot, kr, mach_error_string(kr));
		return -1;
	}
	return 0;
}

static void
audio_clock_patch(void)
{
	static const struct {
		const char *suffix, *label;
		unsigned    sites, doubles;     /* what the build this was written for (iOS 27.2, 24B119) has: audio_clock.h */
	} images[] = {
		{ "/CoreAudio.framework/CoreAudio", "CoreAudio", 29, 3 },                       /* 27 + 2 */
		{ "/AudioToolbox.framework/AudioToolbox", "AudioToolbox", 54, 2 },              /* 53 + 1 */
		{ "/AudioToolboxCore.framework/AudioToolboxCore", "AudioToolboxCore", 2, 2 },
		{ "/caulk.framework/caulk", "caulk", 0, 1 },
	};
	enum { N_IMAGES = sizeof(images) / sizeof(images[0]) };
	static struct ac_edit edits[AC_MAX_EDITS];
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	mach_timebase_info_data_t timebase;
	unsigned sites[N_IMAGES] = { 0 }, doubles[N_IMAGES] = { 0 };
	size_t first[N_IMAGES + 1] = { 0 };     /* the edits of image k are first[k] .. first[k + 1] - 1 */
	unsigned total_doubles = 0, expected_doubles = 0;
	int as_expected = 1;
	struct ac_ops ops = { .page_size = 0, .open = ac_open_page, .close = ac_close_page };
	struct ac_page_state state = { VM_PROT_READ | VM_PROT_EXECUTE };
	size_t found = 0;
	uint32_t site = 0;

	au_console();
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "audio_clock=0") != NULL) {
		au_say("hakios: audiomxd: CoreAudio host clock: audio_clock=0, left as Apple wrote it (24 MHz)\n");
		return;
	}
	if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0 || timebase.denom == 0) {
		au_say("hakios: audiomxd: CoreAudio host clock: no mach_timebase_info, left alone\n");
		return;
	}
	if (timebase.numer == AC_OLD_NUMER && timebase.denom == AC_OLD_DENOM) {
		return;         /* Apple's own counter: nothing is wrong */
	}
	if (timebase.numer != AC_TESTED_NUMER || timebase.denom != AC_TESTED_DENOM) {
		au_say("hakios: audiomxd: CoreAudio host clock: timebase %u/%u is not the one this was looked at with (%u/%u), left alone\n",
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
		const size_t suffix = strlen(images[k].suffix);
		struct ac_section sections[32];
		struct ac_counts counts;
		size_t n_sections, at = found;
		uint32_t text_prot;

		first[k] = found;
		first[k + 1] = found;
		expected_doubles += images[k].doubles;
		for (uint32_t i = 0, n = _dyld_image_count(); i < n && header == NULL; i++) {
			const char *name = _dyld_get_image_name(i);
			const size_t length = name != NULL ? strlen(name) : 0;

			if (length >= suffix && strcmp(name + length - suffix, images[k].suffix) == 0) {
				header = _dyld_get_image_header(i);
			}
		}
		if (header == NULL) {
			au_say("hakios: audiomxd: CoreAudio host clock: %s: not in this process\n", images[k].label);
			as_expected = 0;
			continue;
		}
		memset(&counts, 0, sizeof(counts));
		text_prot = 0;
		n_sections = ac_sections(header, sections, sizeof(sections) / sizeof(sections[0]), &text_prot);
		if (n_sections == 0 || text_prot != (VM_PROT_READ | VM_PROT_EXECUTE)) {
			/* (what it gets back is __TEXT's protection, and it is never to be writable and executable) */
			au_say("hakios: audiomxd: CoreAudio host clock: %s: __TEXT is %#x with %zu sections, not r-x: left alone\n",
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
			au_say("hakios: audiomxd: CoreAudio host clock: %s: found %u ticks->ns sites (%u divides) and %u ns->ticks, %u left alone "
			    "(other use of the register), doubles %u/%u/%u (24e6, 1/24e6, per frame), %zu edits; expected %u sites and %u doubles\n",
			    images[k].label, counts.ticks_to_ns, counts.divides, counts.ns_to_ticks, counts.left_alone, counts.doubles[0],
			    counts.doubles[1], counts.doubles[2], found - at, images[k].sites, images[k].doubles);
			as_expected = 0;
		}
	}
	if (!as_expected) {
		au_say("hakios: audiomxd: CoreAudio host clock: not the build this was checked against, nothing written (24 MHz left)\n");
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
			au_say("hakios: audiomxd: CoreAudio host clock: %s: %u pages, %u sites not as expected, %u pages not opened, %u not put "
			    "back, %u sites put back\n", images[k].label, result.pages, result.mismatched, result.open_failed,
			    result.close_failed, result.rolled_back);
		}
	}
	au_say("hakios: audiomxd: CoreAudio host clock: CoreAudio %u/%u sites, AudioToolbox %u/%u, AudioToolboxCore %u/%u, caulk %u/%u, "
	    "doubles %u/%u (timebase %u/%u, host clock %.0f Hz)\n", sites[0], images[0].sites, sites[1], images[1].sites, sites[2],
	    images[2].sites, sites[3], images[3].sites, total_doubles, expected_doubles, timebase.numer, timebase.denom,
	    1e9 * (double)timebase.denom / (double)timebase.numer);
}

/*
 * Boot-arg mxd_abort=1: off. audiomxd's route discoverer (com.apple.coremedia.routediscoverer.xpc, a FigXPC server) has a
 * watchdog: a client operation that does not finish within the server's timeout calls CoreMedia's timeout handler (unslid
 * 0x18f4123e8), which logs "Self-terminating due to XPC timeout" and traps (brk #1). The handler is called from 0x18f412540:
 *     tbnz w23,#0,0x18f4126ec   (37000d77)
 * where w23 is PROC_FLAG_TRACED from proc_pidinfo(PROC_PIDT_SHORTBSDINFO): a traced process does not abort, and goes on.
 * So that word is rewritten to `b 0x18f4126ec` (1400006b, imm26 = (target - pc) / 4): the timeout is still reached and
 * handled, but the process is not killed, as CoreMedia already does under a debugger. Default on, in audiomxd only. The
 * original word is compared first (any other build is left alone). The page is opened rw- copy, written and put back r-x,
 * as audio_clock_patch does. Lines (to /dev/console when the daemon may open it):
 *   mxd: xpc-timeout abort disabled
 *   mxd: patch skipped (bytes XXXXXXXX): ...
 */
#define MXD_ABORT_AT           0x18f412540UL   /* unslid: the tbnz */
#define MXD_ABORT_TARGET       0x18f4126ecUL   /* unslid: where a traced process goes */

static void
mxd_abort_patch(uintptr_t cache_slide)
{
	const uint32_t original = 0x37000d77;   /* tbnz w23,#0,0x18f4126ec */
	uint32_t *at = (uint32_t *)(MXD_ABORT_AT + cache_slide);
	const int64_t delta = ((int64_t)MXD_ABORT_TARGET - (int64_t)MXD_ABORT_AT) / 4;
	const uint32_t branch = 0x14000000u | ((uint32_t)delta & 0x03ffffffu);
	const vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;

	au_console();
	if (*at != original) {
		au_say("mxd: patch skipped (bytes %08x, not %08x): the timeout abort is left in place\n", *at, original);
		return;
	}
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		au_say("mxd: patch skipped (vm_protect rw- copy: %d): the timeout abort is left in place\n", kr);
		return;
	}
	*at = branch;
	sys_icache_invalidate(at, sizeof(*at));
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		au_say("mxd: vm_protect back to r-x: %d (%s): left readable and writable, not executable\n", kr, mach_error_string(kr));
		return;
	}
	au_say("mxd: xpc-timeout abort disabled\n");
}

/*
 * Boot-arg airplay_ugl=0: off. airplayd (on demand, for com.apple.coremedia.endpointmanager.xpc and the other AirPlay names
 * audiomxd's route discovery looks up) died with SIGSEGV every 5 s as it started (logs/235613-run.log, 52 times; the same pc in
 * all 8 runs that started it): "pc 25b40563c lr 25b6ed440 far 18", unslid AirPlayReceiver+0x11263c (`ldr x0,[x0,#24]; ret`,
 * the getter of the AirPlayReceiverServer's UGL port) called with x0 = 0 from AirPlaySender+0x1d02e4, APEndpointManager's start
 * and stop of the UGL RC-server port ("<APUGLPort> Started/Stopping UGL-RCServer port"). The server is the manager's ivar +0x1b8,
 * left NULL when AirPlayReceiverServerCreate fails (manager_createUGLRCServer logs it and goes on); every other reader of +0x1b8 in
 * AirPlaySender tests it for NULL first (cbz), this function alone does not:
 *     0x25526536c  ldr x20,[x19,#440]     start                0x255265434  ldr x20,[x19,#440]     stop
 *     0x255265370  mov x0,x20             (aa1403e0)           0x255265438  mov x0,x20             (aa1403e0)
 *     0x255265374  bl  getter stub        (94b99dff)           0x25526543c  bl  getter stub        (94b99dcd)
 * (x20 stays the server: the outlined call after it reads it, `mov x0,x20`). Rewritten to the same two instructions with the
 * getter inlined and a NULL test in front:
 *     start: cbz x20, 0x2552654a4 (b40009b4; the function's own return, as when the manager is off); ldr x0,[x20,#24] (f9400e80)
 *     stop:  cbz x20, 0x255265454 (b40000f4; past the port call, status x20 = 0 = noErr); ldr x0,[x20,#24] (f9400e80)
 * With a server both are exactly what was there (the getter is that one load). Default on, in airplayd only (etc/inject.conf,
 * root26-darwin.sh AIRPLAYD); all four words are compared before any is written (any other build is left alone). Lines:
 *   airplayd: ugl port NULL checks in
 *   airplayd: patch skipped (bytes at 0x...: XXXXXXXX, not XXXXXXXX): ...
 */
static const struct {
	uintptr_t at;           /* unslid */
	uint32_t original, patched;
} airplay_ugl_words[] = {
	{ 0x255265370UL, 0xaa1403e0, 0xb40009b4 },   /* mov x0,x20      -> cbz x20, 0x2552654a4 */
	{ 0x255265374UL, 0x94b99dff, 0xf9400e80 },   /* bl getter       -> ldr x0,[x20,#24] */
	{ 0x255265438UL, 0xaa1403e0, 0xb40000f4 },   /* mov x0,x20      -> cbz x20, 0x255265454 */
	{ 0x25526543cUL, 0x94b99dcd, 0xf9400e80 },   /* bl getter       -> ldr x0,[x20,#24] */
};

static void
airplay_ugl_patch(uintptr_t cache_slide)
{
	const size_t count = sizeof(airplay_ugl_words) / sizeof(airplay_ugl_words[0]);
	const vm_address_t first = (vm_address_t)(airplay_ugl_words[0].at + cache_slide) & ~(vm_address_t)(vm_page_size - 1);
	const vm_address_t end = ((vm_address_t)(airplay_ugl_words[count - 1].at + cache_slide) + vm_page_size) &
	    ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;

	au_console();
	for (size_t i = 0; i < count; i++) {
		const uint32_t *at = (const uint32_t *)(airplay_ugl_words[i].at + cache_slide);

		if (*at != airplay_ugl_words[i].original) {
			au_say("airplayd: patch skipped (bytes at %#lx: %08x, not %08x): the ugl port getter is left unguarded\n",
			    (unsigned long)airplay_ugl_words[i].at, *at, airplay_ugl_words[i].original);
			return;
		}
	}
	kr = vm_protect(mach_task_self(), first, end - first, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		au_say("airplayd: patch skipped (vm_protect rw- copy: %d): the ugl port getter is left unguarded\n", kr);
		return;
	}
	for (size_t i = 0; i < count; i++) {
		uint32_t *at = (uint32_t *)(airplay_ugl_words[i].at + cache_slide);

		*at = airplay_ugl_words[i].patched;
	}
	sys_icache_invalidate((void *)first, end - first);
	kr = vm_protect(mach_task_self(), first, end - first, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		au_say("airplayd: vm_protect back to r-x: %d (%s): left readable and writable, not executable\n", kr, mach_error_string(kr));
		return;
	}
	au_say("airplayd: ugl port NULL checks in\n");
}

/*
 * Boot-arg airplay_errlog=0: off. airplayd's main returns 1 when AirPlayXPCServicesStart fails, and the reason (which service
 * start) goes only to os_log, which the console never shows. Every such failure calls APSLogErrorAt in CoreUtils, at unslid
 * 0x2299e9d64 (AirPlaySupport reaches it through the island 0x2580b9bc0: AirPlayXPCServicesStart's cold.1-8 and 13-14 directly,
 * cold.10-12 by the tail 0x255096a78; cold.9 and 15-18 only use LogPrintF and are not seen):
 *     void APSLogErrorAt(OSStatus status, const char *function, int line, Boolean got)
 * It only logs ("%s:%d: %s error %#m", set or got; status 0 is "false condition"), writes nothing but its own stack, and every
 * caller ignores it (void), so a replacement loses nothing a caller relies on. The first four words (checked first) are
 * replaced by "ldr x16, #8; br x16; .quad airplay_aplog_hook" (x16 is the IP0 scratch register, free at a call). The hook
 * prints the call (40 per process; its own level gate is not applied) with the call site and three more frames from the
 * frame pointer chain, then returns to the caller. Default on, in airplayd only, the same vm_protect copy-on-write as
 * airplay_ugl_patch. Lines:
 *   airplayd: APSLogErrorAt hooked (at 0x...)
 *   airplayd: APSLogErrorAt status S (0xH) at FUNCTION:LINE set|got [(false condition)]
 *   airplayd:   frame N IMAGE+0xOFF SYMBOL   -- N 0 is the return address, 1-3 from the frame pointer chain
 *   airplayd: APSLogErrorAt calls past 40: not said
 *   airplayd: APSLogErrorAt not hooked (bytes at 0x...: XXXXXXXX, not XXXXXXXX): ...
 */
static const uintptr_t airplay_errlog_at = 0x2299e9d64UL;
static const uint32_t airplay_errlog_words[4] = { 0xd503237f, 0xd10143ff, 0xa90257f6, 0xa9034ff4 };   /* pacibsp; sub sp,#0x50; stp x22,x21; stp x20,x19 */
static int airplay_errlog_count;

static void
airplay_errlog_str(const char *p, char *out, size_t n)
{
	char buf[64];
	vm_size_t got = 0;

	if (p == NULL || (uintptr_t)p < 4096) {
		strlcpy(out, "(null)", n);
		return;
	}
	if (vm_read_overwrite(mach_task_self(), (vm_address_t)p, sizeof(buf), (vm_address_t)buf, &got) != KERN_SUCCESS) {
		snprintf(out, n, "?%p", (void *)p);     /* (a pointer that is not a string here, or near an unmapped page) */
		return;
	}
	buf[sizeof(buf) - 1] = '\0';
	strlcpy(out, buf, n);
}

static void
airplay_errlog_frame(int index, uintptr_t pc)
{
	Dl_info info;

	if (dladdr((void *)pc, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		au_say("airplayd:   frame %d %s+0x%lx %s\n", index, base != NULL ? base + 1 : info.dli_fname,
		    (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "");
	} else {
		au_say("airplayd:   frame %d %#lx\n", index, (unsigned long)pc);
	}
}

/* (arm64, not arm64e: the caller's saved return addresses carry PAC bits, which the 48-bit mask drops) */
__attribute__((noinline))
static void
airplay_aplog_hook(int32_t status, const char *function, int line, unsigned char got)
{
	const uintptr_t hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
	const uintptr_t lo = hi - pthread_get_stacksize_np(pthread_self());
	uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
	uintptr_t pc = (uintptr_t)__builtin_return_address(0) & 0x0000ffffffffffffUL;
	char name[80];

	if (++airplay_errlog_count > 40) {
		if (airplay_errlog_count == 41) {
			au_say("airplayd: APSLogErrorAt calls past 40: not said\n");
		}
		return;
	}
	airplay_errlog_str(function, name, sizeof(name));
	au_say("airplayd: APSLogErrorAt status %d (%#x) at %s:%d %s%s\n", (int)status, (unsigned)status, name, line,
	    got ? "got" : "set", status == 0 ? " (false condition)" : "");
	airplay_errlog_frame(0, pc);
	fp = (uintptr_t *)fp[0];        /* the caller's frame record: its saved return address is frame 1 */
	for (int n = 1; n <= 3; n++) {
		if ((uintptr_t)fp < lo || (uintptr_t)fp + 16 > hi || ((uintptr_t)fp & 7) != 0) {
			break;
		}
		pc = fp[1] & 0x0000ffffffffffffUL;
		airplay_errlog_frame(n, pc);
		fp = (uintptr_t *)(fp[0] & 0x0000ffffffffffffUL);
	}
}

static void
airplay_errlog_patch(uintptr_t cache_slide)
{
	uint32_t *at = (uint32_t *)(airplay_errlog_at + cache_slide);
	const vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	const uint64_t target = (uint64_t)(uintptr_t)airplay_aplog_hook;
	kern_return_t kr;

	au_console();
	if (((uintptr_t)at & (vm_page_size - 1)) > vm_page_size - 16) {
		au_say("airplayd: APSLogErrorAt not hooked (its 16 bytes cross a page): the error log stays in os_log\n");
		return;
	}
	for (size_t i = 0; i < 4; i++) {
		if (at[i] != airplay_errlog_words[i]) {
			au_say("airplayd: APSLogErrorAt not hooked (bytes at %#lx: %08x, not %08x): the error log stays in os_log\n",
			    (unsigned long)(airplay_errlog_at + 4 * i), at[i], airplay_errlog_words[i]);
			return;
		}
	}
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		au_say("airplayd: APSLogErrorAt not hooked (vm_protect rw- copy: %d): the error log stays in os_log\n", kr);
		return;
	}
	at[0] = 0x58000050u;    /* ldr x16, #8 */
	at[1] = 0xd61f0200u;    /* br x16 */
	memcpy(&at[2], &target, sizeof(target));
	sys_icache_invalidate(at, 16);
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	if (kr != KERN_SUCCESS) {
		au_say("airplayd: vm_protect back to r-x: %d (%s): left readable and writable, not executable\n", kr, mach_error_string(kr));
		return;
	}
	au_say("airplayd: APSLogErrorAt hooked (at %#lx)\n", (unsigned long)(uintptr_t)at);
}

/*
 * Boot-arg airplay_hold=0: off. airplayd is started on demand (EnableTransactions, EnablePressuredExit, no KeepAlive) and,
 * with the UGL patch in, it no longer crashes -- but it goes again within seconds of every start, with nothing on the console
 * (logs/142656-run.log: 41 starts between 143 s and 367 s, about 10 s apart, no crash line, no signal, not in the ps listing).
 * Most likely the clean idle exit of a daemon with no transaction open (memorystatus's ~10 s idle deferral, then the pressured
 * exit), and the client's next look-up starts it again: the start-exit loop. One transaction held for the process's life
 * keeps it up after its first start, as launchd's KeepAlive would without a job change (the job lives in the system volume).
 * os_transaction_create (libxpc) when it is there, xpc_transaction_begin else. An exit() that airplayd makes itself is not
 * stopped; the atexit line tells it apart from a kill (no line). Lines:
 *   airplayd: transaction held (os_transaction_create|xpc_transaction_begin)
 *   airplayd: exit() after N ms   -- airplayd left by itself; its os_log (OSLOG for the job) holds why
 *   airplayd: exit stack N IMAGE+0xOFF   -- who called exit(): dyld's start is main returning (a run-loop timer did not
 *     stop it, logs/231047-run.log, so not an idle -[NSRunLoop run]); an interposed exit() never saw the call
 */
static uint64_t airplay_started;

static void
airplay_exit_note(void)
{
	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	au_say("airplayd: exit() after %llu ms\n",
	    (unsigned long long)((mach_absolute_time() - airplay_started) * tb.numer / tb.denom / 1000000));
	void *frames[12];
	const int n = backtrace(frames, 12);

	for (int i = 0; i < n; i++) {
		Dl_info info;

		if (dladdr(frames[i], &info) != 0 && info.dli_fname != NULL) {
			au_say("airplayd: exit stack %d %s+0x%lx %s\n", i, strrchr(info.dli_fname, '/') + 1,
			    (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "");
		}
	}
}

/*
 * airplayd's os_log copied to the console: its main returns about 30 ms after start (exit stack: dyld's start, logs/232017-run.log),
 * after AirPlayXPCServicesStart's error path logs why ("Error encountered on launch"), and only os_log has that. The format and
 * its arguments (os_log's buffer: summary, count, then descriptor, size, data per argument; the descriptor's high nibble is
 * the type: 0 scalar, 2 string, 4 object). Other processes: straight through.
 */
static void
airplay_log_say(const char *format, const uint8_t *buf, uint32_t size)
{
	char line[600];
	int at = snprintf(line, sizeof(line), "airplayd: log: %s |", format);
	uint32_t i = 2;

	for (unsigned n = 0; size >= 2 && n < buf[1] && i + 2 <= size && at < (int)sizeof(line) - 2; n++) {
		const unsigned type = buf[i] >> 4, len = buf[i + 1];
		const uint8_t *data = buf + i + 2;
		int64_t v = 0;

		if (i + 2 + len > size) {
			break;
		}
		if (type == 0 && (len == 1 || len == 2 || len == 4 || len == 8)) {
			memcpy(&v, data, len);
			if (len == 4) {
				v = (int32_t)v;
			}
			at += snprintf(line + at, sizeof(line) - at, " %lld", (long long)v);
		} else if ((type == 2 || type == 4) && len == 8) {
			const void *ptr;

			memcpy(&ptr, data, 8);
			if (ptr == NULL) {
				at += snprintf(line + at, sizeof(line) - at, " (null)");
			} else if (type == 2) {
				at += snprintf(line + at, sizeof(line) - at, " \"%.200s\"", (const char *)ptr);
			} else {
				CFStringRef d = CFCopyDescription((CFTypeRef)ptr);
				char text[200] = "?";

				if (d != NULL) {
					CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
					CFRelease(d);
				}
				at += snprintf(line + at, sizeof(line) - at, " <%s>", text);
			}
		} else {
			at += snprintf(line + at, sizeof(line) - at, " [t%u/%u]", type, len);
		}
		i += 2 + len;
	}
	au_say("%s\n", line);
}

static void
airplay_os_log(void *dso, os_log_t log, os_log_type_t type, const char *format, uint8_t *buf, uint32_t size)
{
	if (airplay_started != 0) {
		airplay_log_say(format, buf, size);
	}
	_os_log_impl(dso, log, type, format, buf, size);
}
DC_INTERPOSE(airplay_os_log, _os_log_impl);

static void
airplay_os_log_error(void *dso, os_log_t log, os_log_type_t type, const char *format, uint8_t *buf, uint32_t size)
{
	if (airplay_started != 0) {
		airplay_log_say(format, buf, size);
	}
	_os_log_error_impl(dso, log, type, format, buf, size);
}
DC_INTERPOSE(airplay_os_log_error, _os_log_error_impl);

static void
airplay_hold(void)
{
	void *(*create)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "os_transaction_create");
	void (*begin)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "xpc_transaction_begin");
	static void *held;      /* never released */

	airplay_started = mach_absolute_time();
	atexit(airplay_exit_note);
	if (create != NULL && (held = create("org.hakios.airplayd.hold")) != NULL) {
		au_say("airplayd: transaction held (os_transaction_create)\n");
	} else if (begin != NULL) {
		begin();
		au_say("airplayd: transaction held (xpc_transaction_begin)\n");
	} else {
		au_say("airplayd: no transaction call found: idle exits stay\n");
	}
}

/* waitstack=sb, waitstack=app: the main thread's long run-loop turns profiled (ws_turn_say) by waitstack=1's sampler (called
 * from the constructor, on the main thread) */
static void
ws_turn_start(const char *arguments)
{
	const pthread_t me = pthread_self();   /* (the constructor runs on the main thread) */

	ws_main_hi = (uintptr_t)pthread_get_stackaddr_np(me);
	ws_main_lo = ws_main_hi - pthread_get_stacksize_np(me);
	ws_turn_on = true;
	{
		/* (10..10000: below 10 nearly every turn would be said, with sbfull every sample's stack -- a flood) */
		const char *ms = strstr(arguments, "waitstack_ms=");
		const unsigned long value = ms != NULL && (ms == arguments || ms[-1] == ' ') ?
		    strtoul(ms + strlen("waitstack_ms="), NULL, 10) : 0;

		if (value >= 10 && value <= 10000) {
			ws_turn_ms = (unsigned)value;
		}
	}
	ws_full_on = strstr(arguments, "waitstack=sbfull") != NULL || strstr(arguments, "waitstack=appfull") != NULL;
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    ws_turn_observer, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, LONG_MAX,
	    ws_turn_observer, NULL), kCFRunLoopCommonModes);
	wait_stack_start("waitstack=1");
}

__attribute__((constructor))
static void
hakios_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	{
		/* default on (cm_orient_fix=0 off): CoreMotion's CLOrientationNotifier::sendConfiguration looks at its driver interface before
		 * it calls through it (coremotion_fix.h; upstream 06ac0061: without it backboardd, SpringBoard and locationd died in about
		 * one boot of two once the orientation service appeared). On by default (12-16: applied in backboardd, containermanagerd,
		 * audiomxd, no deaths); cm_orient_fix=0 turns it off. The patch compares its words first. */
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || strstr(arguments, "cm_orient_fix=0") == NULL) {
			coremotion_orientation_fix(slide, say);
		}
	}
	{
		/* audiomxd only: the route discoverer's FigXPC timeout does not kill it (mxd_abort_patch; mxd_abort=1 leaves it as Apple wrote it) */
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (strcmp(name, "audiomxd") == 0 && (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
		    strstr(arguments, "mxd_abort=1") == NULL)) {
			mxd_abort_patch(slide);
		}
	}
	/* airplayd: the UGL port getter called without its NULL test (airplay_ugl_patch; airplay_ugl=0 leaves it as Apple wrote it);
	 * nothing else of this library is wanted there */
	if (strcmp(name, "airplayd") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || strstr(arguments, "airplay_ugl=0") == NULL) {
			airplay_ugl_patch(slide);
		}
		/* the reason of a failed start (airplay_errlog_patch; airplay_errlog=0 leaves APSLogErrorAt to os_log) */
		if (strstr(arguments, "airplay_errlog=0") == NULL) {
			airplay_errlog_patch(slide);
		}
		/* held up after its first start (airplay_hold; airplay_hold=0: Apple's idle exit) */
		if (strstr(arguments, "airplay_hold=0") == NULL) {
			airplay_hold();
		}
		return;
	}
	/*
	 * In Settings (or waitstack_app=NAME, wa_args): boot-arg waitstack=launch, its main thread sampled per launch window
	 * (wa_start); waitstack=app, the same turn sampler as waitstack=sb in SpringBoard (waitstack=appfull: every sample's
	 * whole stack too). init puts this library there for either boot-arg (configure_inject). Without the boot-args (its
	 * sandbox may refuse kern.bootargs) Settings gets waitstack=appfull: the library is there then only in an image made with
	 * WAITSTACK_APP=1 (root26-darwin.sh).
	 */
	{
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;
		const bool got = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0;
		const bool launch = got && wa_args(arguments);

		if (strcmp(name, wa_name) == 0) {
			if (launch) {
				wa_start(name);
				return;
			}
			if (!got) {
				strlcpy(arguments, "waitstack=appfull", sizeof(arguments));
			}
			if (strstr(arguments, "waitstack=app") != NULL) {
				/* (an application's stderr goes nowhere: its lines to the console instead, as inject_axdbg.c's) */
				const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

				if (console >= 0) {
					dup2(console, 2);
					close(console);
				}
				say("hakios: %s: main-thread turn sampler on (boot-args %s)\n", name, got ? "read" : "refused");
				ws_turn_start(arguments);
			}
			return;
		}
	}
	if (strcmp(name, "Preferences") == 0) {
		return;
	}
	if (strcmp(name, "SpringBoard") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		/* boot-arg waitstack=sb: the sampler in SpringBoard (its image made with WAITSTACK_SB=1, root26-darwin.sh), and its main
		 * thread's long run loop turns profiled (ws_turn_say) */
		const bool got = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0;

		if (got && strstr(arguments, "waitstack=sb") != NULL) {
			ws_turn_start(arguments);
		}
		return;
	}
	/* audiomxd: the CoreAudio host clock (audio_clock_patch, before the HAL starts) and waitstack=audio's sampler (above);
	 * nothing else of this library is wanted there */
	if (strcmp(name, "audiomxd") == 0) {
		audio_clock_patch();
		audio_sampler_start();
		return;
	}
	if (strcmp(name, "backboardd") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 */
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "ca_vbl=1") != NULL) {
			setenv("CA_FORCE_TIMER", "1", 1);
			say("hakios: ca_vbl=1: CoreAnimation is to take the display driver's refresh notifications\n");
		}
		edr_stub_start(arguments);
		dyld_count_start(arguments);
		wait_stack_start(arguments);
		if (strstr(arguments, "ca_warm_bg=1") != NULL) {
			warmup_off_the_main_thread((uintptr_t)cache, length);
		}
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *equals;

			if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument + 6, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				setenv(setting, equals + 1, 1);
				say("hakios: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		opengl_es();
		window_server_opens_displays();
		window_server_fixes();
		/*
		 * brightness_fixes() is not used for now: with it backboardd no longer took our touch
		 * screen service for its own ("still waiting for a main screen digitizer"), whether the
		 * service was made before or after the touch processing starts. (Most likely it only
		 * moved the start of the event server onto the moment make_service() now knows how to
		 * survive; not tried again since, and until it is, the five seconds stay.)
		 */
		input_start();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}
