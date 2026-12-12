/*
 * libhakios-mediatrace.dylib: a tracer for the media path of Safari's audio and video, inside com.apple.WebKit.GPU (the GPU
 * appex) and mediaplaybackd (darwin/userland/root26-darwin.sh MEDIATRACE=1 builds it and adds its line to etc/inject.conf).
 *
 * The run logs/005830-run.log showed Safari's video shown (one frame) and nothing ever asked the speaker for I/O: the audio plug-in
 * was not started by any client, the audio server saw no AudioQueue or audio unit start. What is not known is in which layer
 * the playback stops: the session (AVAudioSession), the audio decoder (AudioConverter), the renderer and the synchronizer
 * (AVSampleBufferAudioRenderer, AVSampleBufferRenderSynchronizer), the player (AVPlayerItem), the video decoder (VideoToolbox),
 * or the output itself (AudioQueue, RemoteIO). This library says, on /dev/console, each call of those with its result:
 *
 *   hakios: mediatrace: T ms NAME[PID]: WHAT ...
 *
 * T is the uptime in milliseconds (CLOCK_MONOTONIC_RAW, the clock of the kernel's "amp: at MS" lines), NAME the program.
 *
 *   C functions, by dyld's interposing (__DATA,__interpose; the original is called on, its result passed through):
 *     AudioQueueNewOutput, AudioQueueNewOutputWithDispatchQueue, AudioQueuePrime, AudioQueueStart, AudioQueueStop,
 *     AudioOutputUnitStart, AudioOutputUnitStop, AudioUnitInitialize, AudioConverterNew,
 *     VTDecompressionSessionCreate, VTDecompressionSessionDecodeFrame (counted: the decoder that stops is the lead)
 *   Objective-C methods, by wrapping the implementation when the class has it (method_setImplementation, or a method added
 *   to a class that only inherits it; the signature is checked first, a class or method that is not there is left alone):
 *     -[AVAudioSession setCategory:... / setMode:error: / setActive:error: / setActive:withOptions:error:]
 *     -[AVSampleBufferRenderSynchronizer setRate: / setRate:time: / setRate:time:atHostTime: / addRenderer:]
 *     -[AVSampleBufferAudioRenderer init / enqueueSampleBuffer:]
 *     -[AVPlayerItem init...], -[AVPlayer play / setRate: / replaceCurrentItemWithPlayerItem:]
 *   What is not a call, a state that is set from inside AVFoundation (AVSampleBufferAudioRenderer's status and error,
 *   AVPlayerItem's status, error and error log, AVPlayer's time control status), is read every 500 ms (every 2 s after the first minute), for the objects the
 *   wrappers above have seen (held weakly), and said when it changes. (No KVO: an observer that is still registered
 *   when its object goes away is an exception.)
 *
 * Nothing here changes what a call does: the result and the error of each is handed on as it came, nothing is retained for long
 * (the objects that the poll reads are let go on the main queue), every repeated line is rate-limited (the first of each kind,
 * then one in a number; a failure is always said, up to 200 times), and the Objective-C part sits in @try. Off with the
 * environment HAKIOS_NO_MEDIATRACE=1.
 *
 * What was added for the run logs/015157-run.log (Safari's AVPlayer in status 1, rate 1, and no audio ever started):
 *   - AVAudioSession setActive: says its ENTRY and its return with the time it took (a line is stamped when it is said, so a
 *     call that blocked for 3 s looked like two calls 3 s apart).
 *   - a watchdog (its own queue, one tick a second): a call of setActive that has not returned after 1 s is said every second
 *     ("still in the call"), and its thread's stack once (the thread is suspended for the few instructions of copying its
 *     registers and walking its frame pointers inside its own stack; nothing is allocated or locked meanwhile, and the symbols
 *     are looked up after it is resumed). The poll round has the same watchdog, at 3 s: what it is blocked in is its stack.
 *   - a heartbeat every 10 s: the poll's rounds, how long the round in progress has been going, and how many objects are held.
 *   - for each AVPlayerItem, when it changes: loadedTimeRanges (sum of seconds), isPlaybackLikelyToKeepUp,
 *     isPlaybackBufferEmpty, isPlaybackBufferFull and the last event of the access log (bytes transferred, the URI's HOST only,
 *     indicated bitrate, stalls, requests).
 *   - HAKIOS_MT_POLICY0 (a probe, off by default): setCategory:mode:routeSharingPolicy:options:error: is called with policy 0
 *     where the caller gave 1 (long-form audio). "1": in com.apple.WebKit.GPU only; "all": in every process the tracer is in.
 *
 * The switches are read from the environment, else /var/hakios-mediatrace.conf (lines NAME=VALUE; # comments; /var is kept
 * across boots and can be written over SSH), else /hakios/etc/mediatrace.conf (root26-darwin.sh MEDIATRACE=2 writes
 * HAKIOS_MT_POLICY0=1 there: the boot line has no room for exec_env=com.apple.WebKit.GPU:HAKIOS_MT_POLICY0=1). Other switches:
 * HAKIOS_MT_NO_WATCHDOG=1 (no watchdog, no heartbeat, no stack), HAKIOS_MT_NO_STACK=1 (the watchdog says its lines but never
 * suspends a thread).
 */
#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <VideoToolbox/VideoToolbox.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- the console ---- */

static uint64_t
now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static bool mt_off;                     /* HAKIOS_NO_MEDIATRACE=1: nothing said (the interposed functions only pass their calls on) */

static void
say(const char *format, ...)
{
	static int fd = -2;
	char line[512];
	va_list args;
	int n, head;

	if (mt_off) {
		return;
	}
	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	}
	head = snprintf(line, sizeof(line), "hakios: mediatrace: %llu ms %s[%d]: ",
	    (unsigned long long)(now_ns() / 1000000ull), getprogname(), getpid());
	if (head < 0 || head >= (int)sizeof(line) - 2) {
		return;
	}
	va_start(args, format);
	n = vsnprintf(line + head, sizeof(line) - (size_t)head - 1, format, args);
	va_end(args);
	if (n < 0) {
		return;
	}
	n += head;
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	(void)write(fd >= 0 ? fd : 2, line, (size_t)n);     /* one write: the lines of two threads do not mix */
}

/*
 * The switches: the environment, else /var/hakios-mediatrace.conf, else /hakios/etc/mediatrace.conf (lines NAME=VALUE, # starts
 * a comment). Read once, in the constructor, before any thread of ours exists.
 */
static char mt_conf[1536];
static size_t mt_conf_length;

static void
conf_load(void)
{
	static const char *const files[] = { "/var/hakios-mediatrace.conf", "/hakios/etc/mediatrace.conf" };
	size_t length = 0;

	for (unsigned i = 0; i < 2 && length < sizeof(mt_conf) - 2; i++) {
		int fd = open(files[i], O_RDONLY | O_CLOEXEC);
		ssize_t got;

		if (fd < 0) {
			continue;
		}
		got = read(fd, mt_conf + length, sizeof(mt_conf) - 2 - length);
		close(fd);
		if (got > 0) {
			length += (size_t)got;
			mt_conf[length++] = '\n';      /* (a file without a last newline) */
		}
	}
	mt_conf[length] = 0;
	mt_conf_length = length;
	for (size_t i = 0; i < length; i++) {
		if (mt_conf[i] == '\n' || mt_conf[i] == '\r') {
			mt_conf[i] = 0;
		}
	}
}

/* the value of a switch, or NULL; the first file's line wins over the second's */
static const char *
knob(const char *name)
{
	size_t want = strlen(name);
	const char *env = getenv(name);
	size_t length = mt_conf_length;

	if (env != NULL) {
		return env;
	}
	for (size_t i = 0; i < length;) {
		const char *line = mt_conf + i;
		size_t n = strlen(line);

		if (line[0] != '#' && strncmp(line, name, want) == 0 && line[want] == '=') {
			return line + want + 1;
		}
		i += n + 1;
	}
	return NULL;
}

static bool
knob_on(const char *name)
{
	const char *v = knob(name);

	return v != NULL && v[0] != 0 && strcmp(v, "0") != 0;
}

/* the first FIRST calls of a kind said, then one in EVERY */
static bool
nth(unsigned *counter, unsigned first, unsigned every)
{
	unsigned n = __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);

	return n < first || (every != 0 && n % every == 0);
}

/* a call that failed is always said, up to 200 of them */
static bool
failed_said(void)
{
	static unsigned failures;

	return __atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED) < 200;
}

/* a four-character code as text ('aac ', 'lpcm') or, when it is not printable, in hexadecimal */
static const char *
fcc(uint32_t code, char out[12])
{
	char c[4] = { (char)(code >> 24), (char)(code >> 16), (char)(code >> 8), (char)code };
	bool printable = code != 0;

	for (int i = 0; i < 4; i++) {
		printable = printable && c[i] >= 0x20 && c[i] < 0x7f;
	}
	if (printable) {
		snprintf(out, 12, "'%c%c%c%c'", c[0], c[1], c[2], c[3]);
	} else {
		snprintf(out, 12, "0x%x", code);
	}
	return out;
}

/* an OSStatus as a number, and as its four characters when it has them (kAudioQueueErr..., 'what', '!dat') */
static const char *
status_text(OSStatus status, char out[32])
{
	char c[4] = { (char)(status >> 24), (char)(status >> 16), (char)(status >> 8), (char)status };
	bool printable = status != 0;

	for (int i = 0; i < 4; i++) {
		printable = printable && c[i] >= 0x20 && c[i] < 0x7f;
	}
	if (printable) {
		snprintf(out, 32, "%d '%c%c%c%c'", (int)status, c[0], c[1], c[2], c[3]);
	} else {
		snprintf(out, 32, "%d", (int)status);
	}
	return out;
}

static const char *
asbd_text(const AudioStreamBasicDescription *f, char out[96])
{
	char id[12];

	if (f == NULL) {
		return "(null)";
	}
	snprintf(out, 96, "%s %.0f Hz %u ch %u bit flags 0x%x", fcc(f->mFormatID, id), f->mSampleRate, (unsigned)f->mChannelsPerFrame,
	    (unsigned)f->mBitsPerChannel, (unsigned)f->mFormatFlags);
	return out;
}

/* ---- the C functions ---- */

static OSStatus
mt_AudioQueueNewOutput(const AudioStreamBasicDescription *format, AudioQueueOutputCallback callback, void *user,
    CFRunLoopRef run_loop, CFStringRef mode, UInt32 flags, AudioQueueRef *queue)
{
	static unsigned count;
	OSStatus status = AudioQueueNewOutput(format, callback, user, run_loop, mode, flags, queue);

	if (status != 0 ? failed_said() : nth(&count, 40, 10)) {
		char a[96], s[32];

		say("AudioQueueNewOutput(%s) = %s queue %p", asbd_text(format, a), status_text(status, s), queue != NULL ? (void *)*queue : NULL);
	}
	return status;
}

static OSStatus
mt_AudioQueueNewOutputWithDispatchQueue(AudioQueueRef *queue, const AudioStreamBasicDescription *format, UInt32 flags,
    dispatch_queue_t dispatch_queue, AudioQueueOutputCallbackBlock block)
{
	static unsigned count;
	OSStatus status = AudioQueueNewOutputWithDispatchQueue(queue, format, flags, dispatch_queue, block);

	if (status != 0 ? failed_said() : nth(&count, 40, 10)) {
		char a[96], s[32];

		say("AudioQueueNewOutputWithDispatchQueue(%s) = %s queue %p", asbd_text(format, a), status_text(status, s),
		    queue != NULL ? (void *)*queue : NULL);
	}
	return status;
}

static OSStatus
mt_AudioQueuePrime(AudioQueueRef queue, UInt32 frames, UInt32 *prepared)
{
	static unsigned count;
	OSStatus status = AudioQueuePrime(queue, frames, prepared);

	if (status != 0 ? failed_said() : nth(&count, 40, 10)) {
		char s[32];

		say("AudioQueuePrime(%p, %u) = %s prepared %u", (void *)queue, (unsigned)frames, status_text(status, s),
		    prepared != NULL ? (unsigned)*prepared : 0);
	}
	return status;
}

static OSStatus
mt_AudioQueueStart(AudioQueueRef queue, const AudioTimeStamp *start)
{
	static unsigned count;
	OSStatus status = AudioQueueStart(queue, start);

	if (status != 0 ? failed_said() : nth(&count, 60, 10)) {
		char s[32];

		say("AudioQueueStart(%p) = %s", (void *)queue, status_text(status, s));
	}
	return status;
}

static OSStatus
mt_AudioQueueStop(AudioQueueRef queue, Boolean immediate)
{
	static unsigned count;
	OSStatus status = AudioQueueStop(queue, immediate);

	if (status != 0 ? failed_said() : nth(&count, 60, 10)) {
		char s[32];

		say("AudioQueueStop(%p, %s) = %s", (void *)queue, immediate ? "immediate" : "after play", status_text(status, s));
	}
	return status;
}

static const char *
unit_text(AudioUnit unit, char out[40])
{
	AudioComponentDescription d;
	AudioComponent component = unit != NULL ? AudioComponentInstanceGetComponent(unit) : NULL;
	char t[12], s[12];

	if (component == NULL || AudioComponentGetDescription(component, &d) != 0) {
		return "?";
	}
	snprintf(out, 40, "%s/%s", fcc(d.componentType, t), fcc(d.componentSubType, s));
	return out;
}

static OSStatus
mt_AudioOutputUnitStart(AudioUnit unit)
{
	static unsigned count;
	OSStatus status = AudioOutputUnitStart(unit);

	if (status != 0 ? failed_said() : nth(&count, 60, 10)) {
		char s[32], u[40];

		say("AudioOutputUnitStart(%p %s) = %s", (void *)unit, unit_text(unit, u), status_text(status, s));
	}
	return status;
}

static OSStatus
mt_AudioOutputUnitStop(AudioUnit unit)
{
	static unsigned count;
	OSStatus status = AudioOutputUnitStop(unit);

	if (status != 0 ? failed_said() : nth(&count, 60, 10)) {
		char s[32], u[40];

		say("AudioOutputUnitStop(%p %s) = %s", (void *)unit, unit_text(unit, u), status_text(status, s));
	}
	return status;
}

static OSStatus
mt_AudioUnitInitialize(AudioUnit unit)
{
	static unsigned count;
	OSStatus status = AudioUnitInitialize(unit);

	if (status != 0 ? failed_said() : nth(&count, 60, 20)) {
		char s[32], u[40];

		say("AudioUnitInitialize(%p %s) = %s", (void *)unit, unit_text(unit, u), status_text(status, s));
	}
	return status;
}

static OSStatus
mt_AudioConverterNew(const AudioStreamBasicDescription *from, const AudioStreamBasicDescription *to, AudioConverterRef *converter)
{
	static unsigned count;
	OSStatus status = AudioConverterNew(from, to, converter);

	if (status != 0 ? failed_said() : nth(&count, 60, 20)) {
		char a[96], b[96], s[32];

		say("AudioConverterNew(%s -> %s) = %s converter %p", asbd_text(from, a), asbd_text(to, b), status_text(status, s),
		    converter != NULL ? (void *)*converter : NULL);
	}
	return status;
}

static OSStatus
mt_VTDecompressionSessionCreate(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format, CFDictionaryRef specification,
    CFDictionaryRef attributes, const VTDecompressionOutputCallbackRecord *callback, VTDecompressionSessionRef *session)
{
	static unsigned count;
	OSStatus status = VTDecompressionSessionCreate(allocator, format, specification, attributes, callback, session);

	if (status != 0 ? failed_said() : nth(&count, 40, 10)) {
		char c[12], s[32];
		CMVideoDimensions d = { 0, 0 };

		if (format != NULL && CFGetTypeID(format) == CMFormatDescriptionGetTypeID()) {
			d = CMVideoFormatDescriptionGetDimensions(format);
		}
		say("VTDecompressionSessionCreate(%s %dx%d) = %s session %p", format != NULL ? fcc(CMFormatDescriptionGetMediaSubType(format), c) : "?",
		    (int)d.width, (int)d.height, status_text(status, s), session != NULL ? (void *)*session : NULL);
	}
	return status;
}

/* the decoder at work: its calls are counted, the first few said and then one in 100, so that a decoder that stops is seen to */
static OSStatus
mt_VTDecompressionSessionDecodeFrame(VTDecompressionSessionRef session, CMSampleBufferRef sample, VTDecodeFrameFlags flags,
    void *refcon, VTDecodeInfoFlags *info)
{
	static unsigned count;
	OSStatus status = VTDecompressionSessionDecodeFrame(session, sample, flags, refcon, info);

	if (status != 0 ? failed_said() : nth(&count, 5, 100)) {
		char s[32];

		say("VTDecompressionSessionDecodeFrame(%p) = %s (call %u)", (void *)session, status_text(status, s),
		    __atomic_load_n(&count, __ATOMIC_RELAXED));
	}
	return status;
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} mt_interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)mt_AudioQueueNewOutput, (const void *)AudioQueueNewOutput },
	{ (const void *)mt_AudioQueueNewOutputWithDispatchQueue, (const void *)AudioQueueNewOutputWithDispatchQueue },
	{ (const void *)mt_AudioQueuePrime, (const void *)AudioQueuePrime },
	{ (const void *)mt_AudioQueueStart, (const void *)AudioQueueStart },
	{ (const void *)mt_AudioQueueStop, (const void *)AudioQueueStop },
	{ (const void *)mt_AudioOutputUnitStart, (const void *)AudioOutputUnitStart },
	{ (const void *)mt_AudioOutputUnitStop, (const void *)AudioOutputUnitStop },
	{ (const void *)mt_AudioUnitInitialize, (const void *)AudioUnitInitialize },
	{ (const void *)mt_AudioConverterNew, (const void *)AudioConverterNew },
	{ (const void *)mt_VTDecompressionSessionCreate, (const void *)VTDecompressionSessionCreate },
	{ (const void *)mt_VTDecompressionSessionDecodeFrame, (const void *)VTDecompressionSessionDecodeFrame },
};

/* ---- objects seen: held weakly, their state read every second ---- */

enum kind { KIND_RENDERER, KIND_ITEM, KIND_PLAYER, KINDS };
static NSMapTable *seen[KINDS];                 /* object (weak) -> the state last said (strong) */
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *const kind_name[KINDS] = { "AVSampleBufferAudioRenderer", "AVPlayerItem", "AVPlayer" };

static void
see(enum kind kind, id object)
{
	if (object == nil) {
		return;
	}
	pthread_mutex_lock(&seen_lock);
	if (seen[kind] == nil) {
		/* (the objects by their address: their own hash and isEqual: are not called) */
		seen[kind] = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
		    valueOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPersonality];
	}
	if ([seen[kind] objectForKey:object] == nil) {
		static unsigned count;

		[seen[kind] setObject:@"" forKey:object];
		pthread_mutex_unlock(&seen_lock);
		if (nth(&count, 60, 5)) {
			say("%s %p seen", kind_name[kind], (__bridge void *)object);
		}
		return;
	}
	pthread_mutex_unlock(&seen_lock);
}

static NSInteger
integer_of(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);

	return class_respondsToSelector(object_getClass(object), sel) ? ((NSInteger (*)(id, SEL))objc_msgSend)(object, sel) : -999;
}

static id
object_of(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);

	return class_respondsToSelector(object_getClass(object), sel) ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

/* an NSError as "domain code: text" (the underlying error's code after it) */
static NSString *
error_text(id error)
{
	NSString *text;
	NSError *under;

	if (error == nil) {
		return @"none";
	}
	if (![error isKindOfClass:[NSError class]]) {
		return [NSString stringWithFormat:@"(%@)", NSStringFromClass([error class])];
	}
	text = [NSString stringWithFormat:@"%@ %ld: %@", [error domain], (long)[error code], [error localizedDescription]];
	under = [[error userInfo] objectForKey:NSUnderlyingErrorKey];
	if ([under isKindOfClass:[NSError class]]) {
		text = [text stringByAppendingFormat:@" (under: %@ %ld)", [under domain], (long)[under code]];
	}
	return text.length > 240 ? [text substringToIndex:240] : text;
}

static void
error_said(id error, const char *what)
{
	if (error != nil && failed_said()) {
		say("%s error: %s", what, [error_text(error) UTF8String]);
	}
}

/* the state of an object now, as a line */
static NSString *
state_of(enum kind kind, id object)
{
	switch (kind) {
	case KIND_RENDERER:
		/* AVQueuedSampleBufferRenderingStatus: 0 unknown, 1 rendering, 2 failed */
		return [NSString stringWithFormat:@"status %ld error: %@", (long)integer_of(object, "status"), error_text(object_of(object, "error"))];
	case KIND_ITEM: {
		/* AVPlayerItemStatus: 0 unknown, 1 ready to play, 2 failed */
		NSString *log = @"";
		id events = object_of(object_of(object, "errorLog"), "events");

		if ([events isKindOfClass:[NSArray class]] && [events count] > 0) {
			id last = [events lastObject];

			@try {
				log = [NSString stringWithFormat:@" errorLog %lu events, last: code %@ %@ %@", (unsigned long)[events count],
				    [last valueForKey:@"errorStatusCode"], [last valueForKey:@"errorDomain"], [last valueForKey:@"errorComment"]];
			} @catch (id e) {
			}
		}
		return [NSString stringWithFormat:@"status %ld error: %@%@", (long)integer_of(object, "status"), error_text(object_of(object, "error")), log];
	}
	case KIND_PLAYER: {
		/* AVPlayerTimeControlStatus: 0 paused, 1 waiting to play at the specified rate, 2 playing */
		id reason = object_of(object, "reasonForWaitingToPlay");
		float rate = 0;
		SEL sel = sel_registerName("rate");

		if (class_respondsToSelector(object_getClass(object), sel)) {
			rate = ((float (*)(id, SEL))objc_msgSend)(object, sel);
		}
		return [NSString stringWithFormat:@"timeControlStatus %ld rate %.2f waiting for %@ error: %@", (long)integer_of(object, "timeControlStatus"),
		    rate, [reason isKindOfClass:[NSString class]] ? reason : @"-", error_text(object_of(object, "error"))];
	}
	default:
		return @"";
	}
}

static double
seconds(CMTime time)
{
	return CMTIME_IS_NUMERIC(time) ? CMTimeGetSeconds(time) : -1;
}

/* ---- an item's buffer: what it has loaded, whether it can keep up, what the access log says ---- */

static int
bool_of(id object, const char *selector)
{
	SEL sel = sel_registerName(selector);

	return class_respondsToSelector(object_getClass(object), sel) ? (((BOOL (*)(id, SEL))objc_msgSend)(object, sel) ? 1 : 0) : -1;
}

/*
 * The buffer of an item as text. KEY is what is compared between two rounds (the loaded time in whole seconds, the bytes in 64 KB
 * steps: a download that is going on does not make a line every round), LINE what is said.
 */
static void
buffer_of(id item, NSString **key, NSString **line)
{
	double loaded = -1;
	unsigned long ranges = 0;
	id array = object_of(item, "loadedTimeRanges");
	SEL range_sel = sel_registerName("CMTimeRangeValue");
	NSString *access = @"no events";

	if ([array isKindOfClass:[NSArray class]]) {
		loaded = 0;
		for (id value in array) {
			if (ranges >= 16) {
				break;
			}
			ranges++;
			if (class_respondsToSelector(object_getClass(value), range_sel)) {
				/* (an NSValue's CMTimeRangeValue is AVFoundation's; as a struct return it goes through plain objc_msgSend on arm64) */
				CMTimeRange r = ((CMTimeRange (*)(id, SEL))objc_msgSend)(value, range_sel);

				loaded += seconds(r.duration) > 0 ? seconds(r.duration) : 0;
			}
		}
	}
	int keep = bool_of(item, "isPlaybackLikelyToKeepUp"), empty = bool_of(item, "isPlaybackBufferEmpty"), full = bool_of(item, "isPlaybackBufferFull");
	long long bytes = -1;
	long long bytes_step = -1;
	id events = object_of(object_of(item, "accessLog"), "events");

	if ([events isKindOfClass:[NSArray class]] && [events count] > 0) {
		@try {
			id last = [events lastObject];
			NSString *uri = [last valueForKey:@"URI"];
			NSURL *url = [uri isKindOfClass:[NSString class]] ? [NSURL URLWithString:uri] : nil;
			NSString *host = [url host];

			bytes = [[last valueForKey:@"numberOfBytesTransferred"] longLongValue];
			bytes_step = bytes >> 16;
			access = [NSString stringWithFormat:@"%lu events, last: bytes %lld host %@ indicatedBitrate %.0f stalls %ld requests %ld", (unsigned long)[events count], bytes,
			    host != nil ? host : @"?", [[last valueForKey:@"indicatedBitrate"] doubleValue], (long)[[last valueForKey:@"numberOfStalls"] integerValue],
			    (long)[[last valueForKey:@"numberOfMediaRequests"] integerValue]];
		} @catch (id e) {
			access = @"access log unreadable";
		}
	}
	*line = [NSString stringWithFormat:@"loaded %.1f s in %lu ranges, keepUp %d empty %d full %d, access %@", loaded, ranges, keep, empty, full, access];
	*key = [NSString stringWithFormat:@"%ld %lu %d %d %d %lld %@", (long)loaded, ranges, keep, empty, full, bytes_step,
	    [access hasPrefix:@"no"] || [access hasPrefix:@"access"] ? access : [[access componentsSeparatedByString:@" bytes "] firstObject]];
}

/* ---- the poll's own progress, for the watchdog's heartbeat ---- */

static NSMapTable *bufseen;                     /* item (weak) -> the key of the buffer last said */
static unsigned long poll_rounds;
static uint64_t poll_busy_since;                /* ns; 0 when no round is going */
static uint64_t poll_last_ms;
static const char *poll_in_kind;
static uintptr_t poll_in_object;

static int wd_enter(const char *what, unsigned after_ms, bool is_poll, uint64_t *start);
static bool wd_leave(int slot);

static void
poll(void)
{
	uint64_t began;
	int slot = wd_enter("poll round", 3000, true, &began);

	poll_busy_since = began;
	for (int kind = 0; kind < KINDS; kind++) {
		NSArray *objects;

		/*
		 * (the snapshot's and the getters' autoreleased results let go here, while objects still holds each object: a queue of
		 * dispatch's own may not drain its pool until its thread ends)
		 */
		@autoreleasepool {
			pthread_mutex_lock(&seen_lock);
			objects = seen[kind] != nil ? [[seen[kind] keyEnumerator] allObjects] : nil;
			pthread_mutex_unlock(&seen_lock);
			for (id object in objects) {
				NSString *now = nil;

				poll_in_kind = kind_name[kind];
				poll_in_object = (uintptr_t)(__bridge void *)object;
				@try {
					now = state_of((enum kind)kind, object);
				} @catch (id e) {
					continue;
				}
				pthread_mutex_lock(&seen_lock);
				NSString *was = [seen[kind] objectForKey:object];
				bool changed = was != nil && ![was isEqualToString:now];
				if (changed) {
					[seen[kind] setObject:now forKey:object];
				}
				pthread_mutex_unlock(&seen_lock);
				if (changed) {
					static unsigned count;

					if (nth(&count, 400, 0)) {      /* (the first 400 changes, then none) */
						say("%s %p: %s", kind_name[kind], (__bridge void *)object, [now UTF8String]);
					}
				}
				if (kind == KIND_ITEM) {
					NSString *key = nil, *line = nil;

					@try {
						buffer_of(object, &key, &line);
					} @catch (id e) {
						continue;
					}
					pthread_mutex_lock(&seen_lock);
					if (bufseen == nil) {
						bufseen = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
						    valueOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPersonality];
					}
					NSString *before = [bufseen objectForKey:object];
					bool differs = before == nil || ![before isEqualToString:key];
					if (differs) {
						[bufseen setObject:key forKey:object];
					}
					pthread_mutex_unlock(&seen_lock);
					if (differs) {
						static unsigned bcount;

						if (nth(&bcount, 600, 0)) {     /* (the first 600 changes, then none) */
							say("AVPlayerItem %p buffer: %s", (__bridge void *)object, [line UTF8String]);
						}
					}
				}
			}
		}
		/* (the last reference to an object, if this was it, goes on the main queue, where UIKit and AVFoundation expect it) */
		if (objects != nil) {
			dispatch_async(dispatch_get_main_queue(), ^{
				(void)objects;
			});
		}
	}
	poll_in_kind = NULL;
	poll_in_object = 0;
	poll_last_ms = (now_ns() - began) / 1000000ull;
	poll_busy_since = 0;
	__atomic_fetch_add(&poll_rounds, 1, __ATOMIC_RELAXED);
	(void)wd_leave(slot);
}

/*
 * ---- the watchdog ----
 *
 * A call that may block (AVAudioSession setActive:, and the poll round, which reads state AVFoundation keeps in another process)
 * is entered in a slot first and taken out when it returns. A timer on a queue of its own looks at the slots once a second.
 * A call that has been in for AFTER_MS or more is said, every second for a minute and then every 10 s, and its stack once.
 *
 * The stack: the thread is suspended, its registers read (thread_get_state), and its frame pointers followed, inside the
 * bounds of its own stack (taken at the entry), up to WD_FRAMES frames; then it is resumed. Between suspending and resuming
 * nothing is allocated and no lock but the slot lock (held by us, so the thread cannot be inside it) is taken: the thread may
 * hold the malloc lock or dyld's. The names are looked up after it runs again. The slot lock is held for all of it, so a
 * thread that returns from its call meanwhile waits at the lock, and the thread's port cannot be gone or reused.
 */

#define WD_SLOTS 8
#define WD_FRAMES 24

struct wd_slot {
	bool live, is_poll, stacked;
	mach_port_t thread;
	uintptr_t stack_lo, stack_hi;
	uint64_t start_ns;
	unsigned after_ms, said;
	char what[96];
};

static struct wd_slot wd_slots[WD_SLOTS];
static pthread_mutex_t wd_lock = PTHREAD_MUTEX_INITIALIZER;
static bool wd_on, wd_stacks;

static int
wd_enter(const char *what, unsigned after_ms, bool is_poll, uint64_t *start)
{
	int found = -1;
	mach_port_t port;
	pthread_t self;
	uintptr_t hi, lo;

	*start = now_ns();
	if (!wd_on) {
		return -1;
	}
	self = pthread_self();
	hi = (uintptr_t)pthread_get_stackaddr_np(self);
	lo = hi - (uintptr_t)pthread_get_stacksize_np(self);
	port = mach_thread_self();
	pthread_mutex_lock(&wd_lock);
	for (int i = 0; i < WD_SLOTS; i++) {
		struct wd_slot *s = &wd_slots[i];

		if (!s->live) {
			s->live = true;
			s->is_poll = is_poll;
			s->stacked = false;
			s->thread = port;
			s->stack_lo = lo;
			s->stack_hi = hi;
			s->start_ns = *start;
			s->after_ms = after_ms;
			s->said = 0;
			snprintf(s->what, sizeof(s->what), "%s", what);
			found = i;
			break;
		}
	}
	pthread_mutex_unlock(&wd_lock);
	if (found < 0) {
		(void)mach_port_deallocate(mach_task_self(), port);
	}
	return found;
}

/* takes the call out of its slot; true when the watchdog had said it was blocked */
static bool
wd_leave(int slot)
{
	mach_port_t port;
	bool said;

	if (slot < 0) {
		return false;
	}
	pthread_mutex_lock(&wd_lock);
	port = wd_slots[slot].thread;
	said = wd_slots[slot].said > 0;
	wd_slots[slot].live = false;
	wd_slots[slot].thread = MACH_PORT_NULL;
	pthread_mutex_unlock(&wd_lock);
	(void)mach_port_deallocate(mach_task_self(), port);
	return said;
}

/*
 * The frames of a thread: pc, lr, then the return addresses along the chain of frame pointers. The caller holds wd_lock; this
 * suspends and resumes. A register set is read as an array (x0-x28, fp, lr, sp, pc: the layout of arm_thread_state64_t,
 * without the accessors, which strip pointer authentication with an instruction the phone's cores may not have).
 */
static unsigned
wd_capture(struct wd_slot *s, uintptr_t pcs[WD_FRAMES])
{
	_Alignas(16) arm_thread_state64_t state;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	const uint64_t *r = (const uint64_t *)&state;
	const uintptr_t mask = 0x00007fffffffffffull;
	unsigned n = 0;

	if (thread_suspend(s->thread) != KERN_SUCCESS) {
		return 0;
	}
	if (thread_get_state(s->thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
		/* (fp and sp masked as pc and lr: a kernel that signs the thread state it hands out would otherwise fail the bounds below) */
		uintptr_t fp = (uintptr_t)r[29] & mask, sp = (uintptr_t)r[31] & mask;

		pcs[n++] = (uintptr_t)r[32] & mask;
		if (r[30] != 0 && n < WD_FRAMES) {
			pcs[n++] = (uintptr_t)r[30] & mask;
		}
		if (sp >= s->stack_lo && sp < s->stack_hi) {
			while (n < WD_FRAMES && fp >= sp && (fp & 7) == 0 && fp >= s->stack_lo && fp + 16 <= s->stack_hi) {
				uintptr_t next = ((const uintptr_t *)fp)[0] & mask, ret = ((const uintptr_t *)fp)[1] & mask;

				if (ret == 0) {
					break;
				}
				pcs[n++] = ret;
				if (next <= fp) {
					break;
				}
				fp = next;
			}
		}
	}
	(void)thread_resume(s->thread);
	return n;
}

static void
wd_say_stack(const uintptr_t *pcs, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		Dl_info info;
		uintptr_t look = i == 0 ? pcs[i] : pcs[i] - 1;

		if (dladdr((const void *)look, &info) != 0 && info.dli_fname != NULL) {
			const char *image = strrchr(info.dli_fname, '/');

			image = image != NULL ? image + 1 : info.dli_fname;
			if (info.dli_sname != NULL) {
				say("watchdog:   #%u 0x%lx %s`%s+%lu", i, (unsigned long)pcs[i], image, info.dli_sname, (unsigned long)(pcs[i] - (uintptr_t)info.dli_saddr));
			} else {
				say("watchdog:   #%u 0x%lx %s+0x%lx", i, (unsigned long)pcs[i], image, (unsigned long)(pcs[i] - (uintptr_t)info.dli_fbase));
			}
		} else {
			say("watchdog:   #%u 0x%lx", i, (unsigned long)pcs[i]);
		}
	}
}

static void
wd_tick(void)
{
	struct report {
		char what[96];
		uint64_t age_ms;
		mach_port_t thread;
		bool is_poll;
		unsigned n, said;
		const char *in_kind;
		uintptr_t in_object;
		uintptr_t pcs[WD_FRAMES];
		bool stacked_now;
	} reports[WD_SLOTS];
	unsigned count = 0;
	uint64_t now = now_ns();

	pthread_mutex_lock(&wd_lock);
	for (int i = 0; i < WD_SLOTS; i++) {
		struct wd_slot *s = &wd_slots[i];
		uint64_t age_ms = (now - s->start_ns) / 1000000ull;
		struct report *r;

		if (!s->live || age_ms < s->after_ms) {
			continue;
		}
		s->said++;
		if (!(s->said <= 60 || s->said % 10 == 0) && s->stacked) {
			continue;
		}
		r = &reports[count++];
		memcpy(r->what, s->what, sizeof(r->what));
		r->age_ms = age_ms;
		r->thread = s->thread;
		r->is_poll = s->is_poll;
		r->said = s->said;
		r->n = 0;
		r->stacked_now = false;
		r->in_kind = poll_in_kind;
		r->in_object = poll_in_object;
		if (!s->stacked) {
			s->stacked = true;
			r->stacked_now = true;
			if (wd_stacks) {
				r->n = wd_capture(s, r->pcs);
			}
		}
	}
	pthread_mutex_unlock(&wd_lock);
	for (unsigned i = 0; i < count; i++) {
		struct report *r = &reports[i];

		if (r->is_poll) {
			say("watchdog: %s still going after %llu s (thread 0x%x) in %s %p", r->what, (unsigned long long)(r->age_ms / 1000), (unsigned)r->thread,
			    r->in_kind != NULL ? r->in_kind : "(between objects)", (void *)r->in_object);
		} else {
			say("watchdog: -[AVAudioSession %s] still blocked after %llu s (thread 0x%x)", r->what, (unsigned long long)(r->age_ms / 1000), (unsigned)r->thread);
		}
		if (r->stacked_now) {
			if (r->n > 0) {
				say("watchdog: stack of thread 0x%x (%u frames):", (unsigned)r->thread, r->n);
				wd_say_stack(r->pcs, r->n);
			} else if (wd_stacks) {
				say("watchdog: stack of thread 0x%x: none (the thread could not be suspended or read)", (unsigned)r->thread);
			}
		}
	}
}

static unsigned
seen_count(enum kind kind)
{
	unsigned n = 0;

	if (pthread_mutex_trylock(&seen_lock) == 0) {
		n = seen[kind] != nil ? (unsigned)[seen[kind] count] : 0;
		pthread_mutex_unlock(&seen_lock);
	} else {
		n = ~0u;
	}
	return n;
}

static void
wd_heartbeat(void)
{
	static unsigned long last_rounds;
	unsigned long rounds = __atomic_load_n(&poll_rounds, __ATOMIC_RELAXED);
	uint64_t since = poll_busy_since;
	char busy[128] = "";
	unsigned in_flight = 0;

	if (since != 0) {
		const char *k = poll_in_kind;

		snprintf(busy, sizeof(busy), ", the round in progress is %llu ms old in %s %p", (unsigned long long)((now_ns() - since) / 1000000ull),
		    k != NULL ? k : "(between objects)", (void *)poll_in_object);
	}
	pthread_mutex_lock(&wd_lock);
	for (int i = 0; i < WD_SLOTS; i++) {
		if (wd_slots[i].live && !wd_slots[i].is_poll) {
			in_flight++;
		}
	}
	pthread_mutex_unlock(&wd_lock);
	say("heartbeat: poll round %lu (+%lu in 10 s), the last took %llu ms%s; held: %d renderers %d items %d players (-1: busy); setActive calls in flight %u",
	    rounds, rounds - last_rounds, (unsigned long long)poll_last_ms, busy, (int)seen_count(KIND_RENDERER), (int)seen_count(KIND_ITEM),
	    (int)seen_count(KIND_PLAYER), in_flight);
	last_rounds = rounds;
}

static dispatch_source_t wd_timer;

static void
wd_start(void)
{
	dispatch_queue_t queue = dispatch_queue_create("hakios.mediatrace.watchdog", DISPATCH_QUEUE_SERIAL);
	__block unsigned ticks = 0;

	wd_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
	dispatch_source_set_timer(wd_timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, 50 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(wd_timer, ^{
		@autoreleasepool {
			@try {
				wd_tick();
				if (++ticks % 10 == 0) {
					wd_heartbeat();
				}
			} @catch (id e) {
			}
		}
	});
	dispatch_resume(wd_timer);
}

/* ---- the methods ---- */

static NSString *
cs(id string)
{
	return [string isKindOfClass:[NSString class]] ? string : @"(nil)";
}

static void
said_after(id self, BOOL ok, NSError *__autoreleasing *error, const char *what)
{
	(void)self;
	if (!ok && error != NULL) {
		error_said(*error, what);
	}
}

/* AVAudioSession */

static BOOL (*o_sc1)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
h_sc1(id self, SEL cmd, id category, NSError *__autoreleasing *error)
{
	static unsigned count;
	BOOL ok = o_sc1(self, cmd, category, error);

	if (!ok ? failed_said() : nth(&count, 100, 20)) {
		say("-[AVAudioSession setCategory:%s error:] = %s", [cs(category) UTF8String], ok ? "YES" : "NO");
	}
	said_after(self, ok, error, "setCategory:error:");
	return ok;
}

static BOOL (*o_sc2)(id, SEL, id, NSUInteger, NSError *__autoreleasing *);
static BOOL
h_sc2(id self, SEL cmd, id category, NSUInteger options, NSError *__autoreleasing *error)
{
	static unsigned count;
	BOOL ok = o_sc2(self, cmd, category, options, error);

	if (!ok ? failed_said() : nth(&count, 100, 20)) {
		say("-[AVAudioSession setCategory:%s withOptions:0x%lx error:] = %s", [cs(category) UTF8String], (unsigned long)options, ok ? "YES" : "NO");
	}
	said_after(self, ok, error, "setCategory:withOptions:error:");
	return ok;
}

static BOOL (*o_sc3)(id, SEL, id, id, NSUInteger, NSError *__autoreleasing *);
static BOOL
h_sc3(id self, SEL cmd, id category, id mode, NSUInteger options, NSError *__autoreleasing *error)
{
	static unsigned count;
	BOOL ok = o_sc3(self, cmd, category, mode, options, error);

	if (!ok ? failed_said() : nth(&count, 100, 20)) {
		say("-[AVAudioSession setCategory:%s mode:%s options:0x%lx error:] = %s", [cs(category) UTF8String], [cs(mode) UTF8String],
		    (unsigned long)options, ok ? "YES" : "NO");
	}
	said_after(self, ok, error, "setCategory:mode:options:error:");
	return ok;
}

/* HAKIOS_MT_POLICY0: 0 off, 1 in com.apple.WebKit.GPU, 2 in every process the tracer is in ("all") */
static int mt_policy0;

static BOOL (*o_sc4)(id, SEL, id, id, NSUInteger, NSUInteger, NSError *__autoreleasing *);
static BOOL
h_sc4(id self, SEL cmd, id category, id mode, NSUInteger policy, NSUInteger options, NSError *__autoreleasing *error)
{
	static unsigned count, rewrites;
	NSUInteger asked = policy;
	BOOL ok;

	if (policy == 1 && mt_policy0 != 0 && (mt_policy0 == 2 || strcmp(getprogname(), "com.apple.WebKit.GPU") == 0)) {
		policy = 0;
	}
	ok = o_sc4(self, cmd, category, mode, policy, options, error);
	if (policy != asked) {
		if (__atomic_fetch_add(&rewrites, 1, __ATOMIC_RELAXED) < 100) {
			say("-[AVAudioSession setCategory:%s mode:%s routeSharingPolicy:%lu -> %lu (HAKIOS_MT_POLICY0 probe) options:0x%lx error:] = %s", [cs(category) UTF8String],
			    [cs(mode) UTF8String], (unsigned long)asked, (unsigned long)policy, (unsigned long)options, ok ? "YES" : "NO");
		}
	} else if (!ok ? failed_said() : nth(&count, 100, 20)) {
		say("-[AVAudioSession setCategory:%s mode:%s routeSharingPolicy:%lu options:0x%lx error:] = %s", [cs(category) UTF8String],
		    [cs(mode) UTF8String], (unsigned long)policy, (unsigned long)options, ok ? "YES" : "NO");
	}
	said_after(self, ok, error, "setCategory:mode:routeSharingPolicy:options:error:");
	return ok;
}

static BOOL (*o_mode)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
h_mode(id self, SEL cmd, id mode, NSError *__autoreleasing *error)
{
	static unsigned count;
	BOOL ok = o_mode(self, cmd, mode, error);

	if (!ok ? failed_said() : nth(&count, 100, 20)) {
		say("-[AVAudioSession setMode:%s error:] = %s", [cs(mode) UTF8String], ok ? "YES" : "NO");
	}
	said_after(self, ok, error, "setMode:error:");
	return ok;
}

/*
 * setActive: is said when it is entered and when it returns, with the time it took: a line is stamped when it is said, and
 * the line of the return alone made a call that blocked for 3 s look like a second call 3 s later. The call is in a watchdog
 * slot meanwhile. A call that took 500 ms or more, or that the watchdog said was blocked, is always said.
 */
static BOOL (*o_active1)(id, SEL, BOOL, NSError *__autoreleasing *);
static BOOL
h_active1(id self, SEL cmd, BOOL active, NSError *__autoreleasing *error)
{
	static unsigned count;
	bool say_it = nth(&count, 100, 20);
	uint64_t began;
	char what[48];
	int slot;
	BOOL ok;
	uint64_t ms;
	bool blocked;

	snprintf(what, sizeof(what), "setActive:%s error:", active ? "YES" : "NO");
	if (say_it) {
		say("-[AVAudioSession setActive:%s error:] ENTER (thread 0x%x)", active ? "YES" : "NO", (unsigned)pthread_mach_thread_np(pthread_self()));
	}
	slot = wd_enter(what, 1000, false, &began);
	ok = o_active1(self, cmd, active, error);
	blocked = wd_leave(slot);
	ms = (now_ns() - began) / 1000000ull;
	if (!ok ? failed_said() : (say_it || blocked || ms >= 500)) {
		say("-[AVAudioSession setActive:%s error:] = %s (took %llu ms%s)", active ? "YES" : "NO", ok ? "YES" : "NO", (unsigned long long)ms,
		    blocked ? ", was reported blocked" : "");
	}
	said_after(self, ok, error, "setActive:error:");
	return ok;
}

static BOOL (*o_active2)(id, SEL, BOOL, NSUInteger, NSError *__autoreleasing *);
static BOOL
h_active2(id self, SEL cmd, BOOL active, NSUInteger options, NSError *__autoreleasing *error)
{
	static unsigned count;
	bool say_it = nth(&count, 100, 20);
	uint64_t began;
	char what[64];
	int slot;
	BOOL ok;
	uint64_t ms;
	bool blocked;

	snprintf(what, sizeof(what), "setActive:%s withOptions:0x%lx error:", active ? "YES" : "NO", (unsigned long)options);
	if (say_it) {
		say("-[AVAudioSession setActive:%s withOptions:0x%lx error:] ENTER (thread 0x%x)", active ? "YES" : "NO", (unsigned long)options,
		    (unsigned)pthread_mach_thread_np(pthread_self()));
	}
	slot = wd_enter(what, 1000, false, &began);
	ok = o_active2(self, cmd, active, options, error);
	blocked = wd_leave(slot);
	ms = (now_ns() - began) / 1000000ull;
	if (!ok ? failed_said() : (say_it || blocked || ms >= 500)) {
		say("-[AVAudioSession setActive:%s withOptions:0x%lx error:] = %s (took %llu ms%s)", active ? "YES" : "NO", (unsigned long)options, ok ? "YES" : "NO",
		    (unsigned long long)ms, blocked ? ", was reported blocked" : "");
	}
	said_after(self, ok, error, "setActive:withOptions:error:");
	return ok;
}

/* AVSampleBufferRenderSynchronizer */

static NSUInteger
renderer_count(id self)
{
	id renderers = object_of(self, "renderers");

	return [renderers isKindOfClass:[NSArray class]] ? [renderers count] : 0;
}

static void (*o_rate)(id, SEL, float);
static void
h_rate(id self, SEL cmd, float rate)
{
	static unsigned count;

	o_rate(self, cmd, rate);
	if (nth(&count, 100, 10)) {
		say("-[AVSampleBufferRenderSynchronizer %p setRate:%.2f] (%lu renderers)", (__bridge void *)self, rate, (unsigned long)renderer_count(self));
	}
}

static void (*o_rate_time)(id, SEL, float, CMTime);
static void
h_rate_time(id self, SEL cmd, float rate, CMTime time)
{
	static unsigned count;

	o_rate_time(self, cmd, rate, time);
	if (nth(&count, 100, 10)) {
		say("-[AVSampleBufferRenderSynchronizer %p setRate:%.2f time:%.3f s] (%lu renderers)", (__bridge void *)self, rate, seconds(time),
		    (unsigned long)renderer_count(self));
	}
}

static void (*o_rate_time_host)(id, SEL, float, CMTime, CMTime);
static void
h_rate_time_host(id self, SEL cmd, float rate, CMTime time, CMTime host)
{
	static unsigned count;

	o_rate_time_host(self, cmd, rate, time, host);
	if (nth(&count, 100, 10)) {
		say("-[AVSampleBufferRenderSynchronizer %p setRate:%.2f time:%.3f s atHostTime:%.3f s] (%lu renderers)", (__bridge void *)self, rate,
		    seconds(time), seconds(host), (unsigned long)renderer_count(self));
	}
}

static void (*o_add)(id, SEL, id);
static void
h_add(id self, SEL cmd, id renderer)
{
	static unsigned count;

	o_add(self, cmd, renderer);
	see(KIND_RENDERER, renderer);
	if (nth(&count, 100, 10)) {
		say("-[AVSampleBufferRenderSynchronizer %p addRenderer:%p (%s)] (%lu renderers)", (__bridge void *)self, (__bridge void *)renderer,
		    renderer != nil ? class_getName(object_getClass(renderer)) : "nil", (unsigned long)renderer_count(self));
	}
}

/* AVSampleBufferAudioRenderer */

/*
 * (The init wrappers take and give plain pointers: an init consumes its receiver and returns its result retained, which a
 * wrapper typed with id would, under ARC, retain once more and autorelease. As void * the reference is handed on untouched.)
 */
static void *(*o_renderer_init)(void *, SEL);
static void *
h_renderer_init(void *self, SEL cmd)
{
	void *result = o_renderer_init(self, cmd);

	see(KIND_RENDERER, (__bridge id)result);
	return result;
}

static unsigned enqueued;
static void (*o_enqueue)(id, SEL, CMSampleBufferRef);
static void
h_enqueue(id self, SEL cmd, CMSampleBufferRef sample)
{
	unsigned n = __atomic_fetch_add(&enqueued, 1, __ATOMIC_RELAXED);

	o_enqueue(self, cmd, sample);
	if (n < 5 || n % 100 == 0) {
		see(KIND_RENDERER, self);
		say("-[AVSampleBufferAudioRenderer %p enqueueSampleBuffer:] #%u: %ld samples at %.3f s, %.3f s long", (__bridge void *)self, n + 1,
		    sample != NULL ? (long)CMSampleBufferGetNumSamples(sample) : -1L, sample != NULL ? seconds(CMSampleBufferGetPresentationTimeStamp(sample)) : -1.0,
		    sample != NULL ? seconds(CMSampleBufferGetDuration(sample)) : -1.0);
	}
}

/* AVPlayerItem */

static void *(*o_item1)(void *, SEL, void *, void *);
static void *
h_item1(void *self, SEL cmd, void *asset, void *keys)
{
	void *result = o_item1(self, cmd, asset, keys);

	see(KIND_ITEM, (__bridge id)result);
	return result;
}

static void *(*o_item2)(void *, SEL, void *);
static void *
h_item2(void *self, SEL cmd, void *asset)
{
	void *result = o_item2(self, cmd, asset);

	see(KIND_ITEM, (__bridge id)result);
	return result;
}

static void *(*o_item3)(void *, SEL, void *);
static void *
h_item3(void *self, SEL cmd, void *url)
{
	void *result = o_item3(self, cmd, url);

	see(KIND_ITEM, (__bridge id)result);
	return result;
}

/* AVPlayer */

static void (*o_play)(id, SEL);
static void
h_play(id self, SEL cmd)
{
	static unsigned count;

	see(KIND_PLAYER, self);
	o_play(self, cmd);
	if (nth(&count, 100, 10)) {
		say("-[AVPlayer %p play] (item %p)", (__bridge void *)self, (__bridge void *)object_of(self, "currentItem"));
	}
}

static void (*o_player_rate)(id, SEL, float);
static void
h_player_rate(id self, SEL cmd, float rate)
{
	static unsigned count;

	see(KIND_PLAYER, self);
	o_player_rate(self, cmd, rate);
	if (nth(&count, 100, 10)) {
		say("-[AVPlayer %p setRate:%.2f] (item %p)", (__bridge void *)self, rate, (__bridge void *)object_of(self, "currentItem"));
	}
}

static void (*o_replace)(id, SEL, id);
static void
h_replace(id self, SEL cmd, id item)
{
	static unsigned count;

	see(KIND_PLAYER, self);
	see(KIND_ITEM, item);
	o_replace(self, cmd, item);
	if (nth(&count, 100, 10)) {
		say("-[AVPlayer %p replaceCurrentItemWithPlayerItem:%p]", (__bridge void *)self, (__bridge void *)item);
	}
}

/* ---- the installing ---- */

struct hook {
	const char *class_name;
	const char *selector;
	const char *signature;          /* return and argument types, their first characters: "B@:@@Q^" is BOOL f(id, SEL, id, id, NSUInteger, T *) */
	IMP replacement;
	IMP *original;
	bool done;
};

#define HOOK(cls, sel, sig, fn, orig) { cls, sel, sig, (IMP)(fn), (IMP *)&(orig), false }
static struct hook hooks[] = {
	HOOK("AVAudioSession", "setCategory:error:", "B@:@^", h_sc1, o_sc1),
	HOOK("AVAudioSession", "setCategory:withOptions:error:", "B@:@Q^", h_sc2, o_sc2),
	HOOK("AVAudioSession", "setCategory:mode:options:error:", "B@:@@Q^", h_sc3, o_sc3),
	HOOK("AVAudioSession", "setCategory:mode:routeSharingPolicy:options:error:", "B@:@@QQ^", h_sc4, o_sc4),
	HOOK("AVAudioSession", "setMode:error:", "B@:@^", h_mode, o_mode),
	HOOK("AVAudioSession", "setActive:error:", "B@:B^", h_active1, o_active1),
	HOOK("AVAudioSession", "setActive:withOptions:error:", "B@:BQ^", h_active2, o_active2),
	HOOK("AVSampleBufferRenderSynchronizer", "setRate:", "v@:f", h_rate, o_rate),
	HOOK("AVSampleBufferRenderSynchronizer", "setRate:time:", "v@:f{", h_rate_time, o_rate_time),
	HOOK("AVSampleBufferRenderSynchronizer", "setRate:time:atHostTime:", "v@:f{{", h_rate_time_host, o_rate_time_host),
	HOOK("AVSampleBufferRenderSynchronizer", "addRenderer:", "v@:@", h_add, o_add),
	HOOK("AVSampleBufferAudioRenderer", "init", "@@:", h_renderer_init, o_renderer_init),
	HOOK("AVSampleBufferAudioRenderer", "enqueueSampleBuffer:", "v@:^", h_enqueue, o_enqueue),
	HOOK("AVPlayerItem", "initWithAsset:automaticallyLoadedAssetKeys:", "@@:@@", h_item1, o_item1),
	HOOK("AVPlayerItem", "initWithAsset:", "@@:@", h_item2, o_item2),
	HOOK("AVPlayerItem", "initWithURL:", "@@:@", h_item3, o_item3),
	HOOK("AVPlayer", "play", "v@:", h_play, o_play),
	HOOK("AVPlayer", "setRate:", "v@:f", h_player_rate, o_player_rate),
	HOOK("AVPlayer", "replaceCurrentItemWithPlayerItem:", "v@:@", h_replace, o_replace),
};
#define HOOKS (sizeof(hooks) / sizeof(hooks[0]))

/* does the method have this signature (first characters of the return type and of each argument)? */
static bool
signature_is(Method method, const char *want)
{
	unsigned n = method_getNumberOfArguments(method);
	char type[16];

	if (strlen(want) != n + 1) {
		return false;
	}
	method_getReturnType(method, type, sizeof(type));
	if (type[0] != want[0]) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		method_getArgumentType(method, i, type, sizeof(type));
		if (type[0] != want[1 + i]) {
			return false;
		}
	}
	return true;
}

/* one hook put in, if its class and method are there and the method is what it is written for; true when it is done with */
static bool
install_one(struct hook *h)
{
	Class cls = objc_getClass(h->class_name);
	SEL sel = sel_registerName(h->selector);
	Method method;
	IMP prior;

	if (cls == Nil) {
		return false;
	}
	method = class_getInstanceMethod(cls, sel);
	if (method == NULL) {
		return false;
	}
	if (!signature_is(method, h->signature)) {
		say("hook -[%s %s] left alone: its signature is %s", h->class_name, h->selector, method_getTypeEncoding(method));
		return true;
	}
	prior = method_getImplementation(method);
	*h->original = prior;           /* (before it is replaced: the wrapper is never called without it) */
	if (!class_addMethod(cls, sel, h->replacement, method_getTypeEncoding(method))) {
		/* the class has the method of its own: its implementation is replaced */
		*h->original = method_setImplementation(method, h->replacement);
	}
	say("hooked -[%s %s]", h->class_name, h->selector);
	return true;
}

static void
install_round(void)
{
	bool all = true, pending = false;

	for (unsigned i = 0; i < HOOKS; i++) {
		if (!hooks[i].done) {
			pending = true;
			@try {
				hooks[i].done = install_one(&hooks[i]);
			} @catch (id e) {
				hooks[i].done = true;
			}
			all = all && hooks[i].done;
		}
	}
	if (pending && all) {
		say("all %u hooks are in", (unsigned)HOOKS);
	}
}

static dispatch_queue_t mt_queue;

/*
 * The rounds: every 500 ms for the first minute, every 2 s after it. Each round puts in the hooks whose class has appeared (AVFoundation
 * may be loaded late; up to 600 rounds, about 20 minutes) and reads the state of the objects seen.
 */
static void
tick(unsigned n)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (n < 120 ? 500 : 2000) * NSEC_PER_MSEC), mt_queue, ^{
		if (n < 600) {
			install_round();
		}
		poll();
		tick(n + 1);
	});
}

__attribute__((constructor)) static void
mediatrace_start(void)
{
	if (getenv("HAKIOS_NO_MEDIATRACE") != NULL) {
		mt_off = true;
		return;
	}
	conf_load();
	{
		const char *p0 = knob("HAKIOS_MT_POLICY0");

		mt_policy0 = p0 == NULL || p0[0] == 0 || strcmp(p0, "0") == 0 ? 0 : strcmp(p0, "all") == 0 ? 2 : 1;
	}
	wd_on = !knob_on("HAKIOS_MT_NO_WATCHDOG");
	wd_stacks = wd_on && !knob_on("HAKIOS_MT_NO_STACK");
	say("tracer in (%u hooks to put in, the audio and video functions interposed; policy0 %d, watchdog %d, stacks %d)", (unsigned)HOOKS, mt_policy0,
	    (int)wd_on, (int)wd_stacks);
	if (wd_on) {
		wd_start();
	}
	mt_queue = dispatch_queue_create("hakios.mediatrace", DISPATCH_QUEUE_SERIAL);
	dispatch_async(mt_queue, ^{
		install_round();
		tick(0);
	});
}
