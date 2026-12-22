/*
 * HakiosAudio.driver: the output device of Darwin on this machine.
 *
 * Audio devices reach the audio server's hardware layer (the "HAL" of CoreAudio, inside
 * mediaserverd) in two ways: kernel drivers through IOAudio2 -- that is how an iPhone's own
 * speaker, codec and microphones arrive, and none of it exists here -- and plug-ins in
 * /System/Library/Audio/Plug-Ins/HAL, which is how Bluetooth, AirPlay, CarPlay and USB audio
 * arrive. This is such a plug-in. Its interface is the one macOS documents for user-space
 * audio drivers (AudioServerPlugIn: a CFPlugIn with one COM-style table of functions; the HAL
 * asks for objects and their properties, then runs the I/O); the Darwin SDK has no header for it,
 * so what is needed of it is declared below.
 *
 * Above the HAL sits the virtual audio device (/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin),
 * through which everything in Darwin is routed. It knows an iPhone's own devices by their names
 * (their UIDs) and makes a port of each: "Speaker" becomes the speaker port, the route an iPhone
 * with nothing plugged in plays through, with a volume, the volume display and the place in
 * Control Center that go with it. So this presents four devices under those names:
 *
 *   "Speaker"   a stereo output whose samples are written to /dev/hakios-audio, where the
 *               kernel takes them to whatever can play them (see sys/board/audio.h), and a
 *               stereo input that is always silent (on an iPhone: what the amplifiers measure)
 *   "Hawking"   one silent input and nothing else. The virtual audio device will not build the
 *               speaker route without a second virtual device of its own (its type 'vhaw', a
 *               mandatory companion of the default one in the iPhone X's routing tables) whose
 *               only port is this input; without it everything stays on the null port.
 *   "Actuator"  one output of one channel: the iPhone's Taptic Engine, on which Darwin plays its
 *               haptics as waveforms (through the chain 'd22_actuator_general'); its samples go to
 *               the kernel's motor driver, /dev/hakios-haptic (see actuator_write())
 *   "Codec"     one input of one channel: on an iPhone, the audio codec that the built-in
 *               microphones are on, of which the virtual audio device makes the built-in microphone
 *               port; its samples come from the kernel, /dev/hakios-mic (the phone's main
 *               microphone, boot-arg mic=4), which listens only while this input runs (see codec_read())
 *
 * CoreAudio's own null device ("Null_Device", described in the framework's Info.plist, playing
 * into nowhere) stays as it is: it is the only device the virtual audio device takes while it
 * starts, and ours are taken a moment later, when it says it allows all devices.
 *
 * What is played through the speaker port passes the iPhone X's chain of effects for its own
 * speakers first ('d22_speaker_general', from /Library/Audio/Tunings/D22: equalisers,
 * compressors, speaker protection), at the volume Darwin has set.
 *
 * The device has no clock but the system's: it claims to play exactly HAKIOS_AUDIO_RATE frames
 * a second of mach_absolute_time(), and the HAL's I/O thread paces itself by that.
 *
 * The speaker's output has a volume control, as the iPhone's own speaker has: what is set on it
 * goes to the kernel (ioctl HAKIOS_AUDIO_SET_VOLUME), which sets the amplifiers' level by it -- on
 * the phone, so far under the loudest it allows. Its scale is 48 dB in a straight line of
 * decibels, 3 dB for each of Darwin's sixteen steps; 0 is silence. What Darwin does with it (the phone,
 * 15 October): the virtual audio device sets it once, to its top (0 dB), when it takes the
 * device, and leaves it there -- its routing tables keep the iPhone X's speaker in software volume
 * mode, so the volume buttons and Control Center scale the samples themselves, and at 0 what is
 * written is silence (on which the kernel keeps the amplifiers off).
 *
 * boot-arg audio_routes=1 (0, default: none of what follows exists; the kernel exports it as sysctl hw.audio.routes, which this
 * plug-in reads): the receiver and the headphones as VirtualAudio finds them on an iPhone, on the device "Codec".
 * VirtualAudio (Device_Codec_Aspen) makes its ports of the output scope's controls of the codec: the headphones port 'phpw' where
 * the device has the property 'jack' (kAudioDevicePropertyJackIsConnected) on its output scope, with the mute control of element 1;
 * the line-out 'plou' with element 2; the receiver 'prec' with the mute control of element 3; the speaker 'pspk' with element 4 (the
 * Speaker device is the speaker here: the codec has none) and the headphone accessory 'phac' with element 5. So the codec gets:
 *   - a stereo 16-bit 48 kHz output, whose samples are consumed as silence (nothing is written to the kernel's sink: the
 *     earpiece and the headphones have no driver, and the speaker is the Speaker device's);
 *   - mute controls on the output scope, elements 1 (headphones) and 3 (receiver);
 *   - an output data source control (receiver 'rcvr', headphones 'hdpn'), whose choice, and the codec's I/O starting and
 *     stopping, are told to the kernel (ioctl HAKIOS_AUDIO_SET_ROUTE of /dev/hakios-audio: 0 speaker, 1 receiver, 2 headphones),
 *     which logs the changes; at the codec's stop the route is the speaker again;
 *   - 'jack' on the output scope: always 0, nothing plugged in.
 * (The data source IDs are guesses: VirtualAudio has no list of output ones to be read from its code; the line "data source set to"
 * and the codec lines below say what it actually asks for and sets.)
 * audio_codec_log=1 (default off; on with audio_routes=1): a line, once for each, for every HasProperty, GetPropertyData and
 * SetPropertyData VirtualAudio and the HAL make on the codec ("hakios: audio: codec has|get|set ..." with object, selector, scope
 * and element; set also with the first words of the value), at most CODEC_LOG_LINES of them.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../../userland/userland/src/board/audio.h"

/* ---- the AudioServerPlugIn interface (macOS: CoreAudio/AudioServerPlugIn.h, AudioHardwareBase.h) ---- */

typedef UInt32 AudioObjectID;
typedef struct {
	UInt32 mSelector, mScope, mElement;
} AudioObjectPropertyAddress;
typedef struct {
	AudioStreamBasicDescription mFormat;
	AudioValueRange mSampleRateRange;
} AudioStreamRangedDescription;
typedef struct {
	UInt32 mClientID;
	pid_t mProcessID;
	Boolean mIsNativeEndian;
	CFStringRef mBundleID;
} AudioServerPlugInClientInfo;
typedef struct {
	UInt64 mIOCycleCounter;
	UInt32 mNominalIOBufferFrameSize;
	AudioTimeStamp mCurrentTime, mInputTime, mOutputTime;
	Float64 mMasterHostTicksPerFrame, mDeviceHostTicksPerFrame;
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInHostInterface AudioServerPlugInHostInterface;
typedef const AudioServerPlugInHostInterface *AudioServerPlugInHostRef;
struct AudioServerPlugInHostInterface {
	OSStatus (*PropertiesChanged)(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *);
	OSStatus (*CopyFromStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *);
	OSStatus (*WriteToStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef);
	OSStatus (*DeleteFromStorage)(AudioServerPlugInHostRef, CFStringRef);
	OSStatus (*RequestDeviceConfigurationChange)(AudioServerPlugInHostRef, AudioObjectID, UInt64, void *);
};

typedef struct AudioServerPlugInDriverInterface AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;
struct AudioServerPlugInDriverInterface {
	void *_reserved;
	HRESULT (*QueryInterface)(void *, REFIID, LPVOID *);
	ULONG (*AddRef)(void *);
	ULONG (*Release)(void *);
	OSStatus (*Initialize)(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
	OSStatus (*CreateDevice)(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
	OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef, AudioObjectID);
	OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	Boolean (*HasProperty)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
	OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
	OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32 *);
	OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, UInt32 *, void *);
	OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, const void *);
	OSStatus (*StartIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*StopIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
	OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
	OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
	OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *, void *, void *);
	OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
};

#define kAudioServerPlugInTypeUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0x44, 0x3A, 0xBA, 0xB8, 0xE7, 0xB3, 0x49, 0x1A, \
	    0xB9, 0x85, 0xBE, 0xB9, 0x18, 0x70, 0x30, 0xDB)
#define kAudioServerPlugInDriverInterfaceUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0xEE, 0xA5, 0x77, 0x3D, 0xCC, 0x43, \
	    0x49, 0xF1, 0x8E, 0x00, 0x8F, 0x96, 0xE7, 0xD2, 0x3B, 0x17)

enum {
	kAudioHardwareUnknownPropertyError = 'who?', kAudioHardwareBadPropertySizeError = '!siz',
	kAudioHardwareIllegalOperationError = 'nope', kAudioHardwareBadObjectError = '!obj',
	kAudioHardwareUnsupportedOperationError = 'unop', kAudioDeviceUnsupportedFormatError = '!dat',

	kAudioObjectPropertyScopeGlobal = 'glob', kAudioObjectPropertyScopeInput = 'inpt', kAudioObjectPropertyScopeOutput = 'outp',

	kAudioObjectClassID = 'aobj', kAudioPlugInClassID = 'aplg', kAudioDeviceClassID = 'adev', kAudioStreamClassID = 'astr',

	kAudioObjectPropertyBaseClass = 'bcls', kAudioObjectPropertyClass = 'clas', kAudioObjectPropertyOwner = 'stdv',
	kAudioObjectPropertyName = 'lnam', kAudioObjectPropertyManufacturer = 'lmak', kAudioObjectPropertyOwnedObjects = 'ownd',

	kAudioPlugInPropertyBoxList = 'box#', kAudioPlugInPropertyTranslateUIDToBox = 'uidb',
	kAudioPlugInPropertyDeviceList = 'dev#', kAudioPlugInPropertyTranslateUIDToDevice = 'uidd',
	kAudioPlugInPropertyResourceBundle = 'rsrc',

	kAudioDevicePropertyDeviceUID = 'uid ', kAudioDevicePropertyModelUID = 'muid', kAudioDevicePropertyTransportType = 'tran',
	kAudioDevicePropertyRelatedDevices = 'akin', kAudioDevicePropertyClockDomain = 'clkd',
	kAudioDevicePropertyDeviceIsAlive = 'livn', kAudioDevicePropertyDeviceIsRunning = 'goin',
	kAudioDevicePropertyDeviceCanBeDefaultDevice = 'dflt', kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = 'sflt',
	kAudioDevicePropertyLatency = 'ltnc', kAudioDevicePropertyStreams = 'stm#', kAudioObjectPropertyControlList = 'ctrl',
	kAudioDevicePropertySafetyOffset = 'saft', kAudioDevicePropertyNominalSampleRate = 'nsrt',
	kAudioDevicePropertyAvailableNominalSampleRates = 'nsr#', kAudioDevicePropertyIsHidden = 'hidn',
	kAudioDevicePropertyPreferredChannelsForStereo = 'dch2', kAudioDevicePropertyZeroTimeStampPeriod = 'ring',
	kAudioDevicePropertyJackIsConnected = 'jack',
	kAudioDevicePropertyBufferFrameSize = 'fsiz', kAudioDevicePropertyBufferFrameSizeRange = 'fsz#',
	kAudioSelectorControlClassID = 'slct', kAudioDataSourceControlClassID = 'dsrc',
	kAudioSelectorControlPropertyCurrentItem = 'scci', kAudioSelectorControlPropertyAvailableItems = 'scai',
	kAudioSelectorControlPropertyItemName = 'scin', kAudioSelectorControlPropertyItemKind = 'clkk',

	kAudioStreamPropertyIsActive = 'sact', kAudioStreamPropertyDirection = 'sdir', kAudioStreamPropertyTerminalType = 'term',
	kAudioStreamPropertyStartingChannel = 'schn', kAudioStreamPropertyLatency = 'ltnc',
	kAudioStreamPropertyVirtualFormat = 'sfmt', kAudioStreamPropertyAvailableVirtualFormats = 'sfma',
	kAudioStreamPropertyPhysicalFormat = 'pft ', kAudioStreamPropertyAvailablePhysicalFormats = 'pfta',

	kAudioStreamTerminalTypeSpeaker = 'spkr', kAudioStreamTerminalTypeMicrophone = 'micr',

	kAudioServerPlugInIOOperationReadInput = 'read', kAudioServerPlugInIOOperationWriteMix = 'rite',

	kAudioBooleanControlClassID = 'togl', kAudioMuteControlClassID = 'mute', kAudioBooleanControlPropertyValue = 'bcvl',
	kAudioLevelControlClassID = 'levl', kAudioVolumeControlClassID = 'vlme',
	kAudioControlPropertyScope = 'cscp', kAudioControlPropertyElement = 'celm',
	kAudioLevelControlPropertyScalarValue = 'lcsv', kAudioLevelControlPropertyDecibelValue = 'lcdv',
	kAudioLevelControlPropertyDecibelRange = 'lcdr', kAudioLevelControlPropertyConvertScalarToDecibels = 'lcsd',
	kAudioLevelControlPropertyConvertDecibelsToScalar = 'lcds',
};

/* ---- the devices ---------------------------------------------------------------------------------- */

/*
 * Object numbers are ours to choose. A device's streams follow it: its output (if it has one),
 * then its input.
 */
enum {
	OBJECT_PLUGIN = 1,
	OBJECT_SPEAKER, OBJECT_SPEAKER_OUTPUT, OBJECT_SPEAKER_INPUT,
	OBJECT_HAWKING, OBJECT_HAWKING_INPUT,
	OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT,
	OBJECT_CODEC, OBJECT_CODEC_INPUT,
	OBJECT_SPEAKER_VOLUME,          /* the speaker output's volume control */
	OBJECT_CODEC_SOURCE,            /* the codec input's data source control: its microphones */
	/* audio_routes=1 only (what they are is answered only then, and the codec's output stream exists only then) */
	OBJECT_CODEC_OUTPUT,            /* the codec's output stream: stereo, consumed as silence */
	OBJECT_CODEC_MUTE_HP,           /* the output scope's mute control, element 1: VirtualAudio's headphones port ('phpw') */
	OBJECT_CODEC_MUTE_REC,          /* element 3: the receiver port ('prec') */
	OBJECT_CODEC_OUTSRC,            /* the codec output's data source control: receiver and headphones */
	OBJECT_LAST = OBJECT_CODEC_OUTSRC
};

#define VOLUME_RANGE_DB         48.0    /* from the loudest the kernel allows down to the quietest step above 0 */

struct device {
	AudioObjectID object;
	CFStringRef uid;                /* the name the virtual audio device knows it by */
	AudioObjectID output, input;    /* its streams; 0 = none */
	UInt32 output_channels, input_channels;
	/* its clock, running while anybody does I/O */
	unsigned running;               /* how many clients have started I/O */
	UInt64 anchor;                  /* mach_absolute_time() when the first of them did (read and written atomically) */
	/*
	 * What its I/O has done, for the lines at its start and stop and the five-second report (see io_reporter()):
	 * written by the HAL's real-time thread for this device only, read elsewhere with relaxed atomics -- a count a
	 * cycle late is of no matter there, and the real-time thread takes no lock for it.
	 */
	UInt64 cycles;                  /* I/O cycles since the plug-in was loaded */
	UInt64 last_cycle;              /* the HAL's own counter of the cycle last counted, plus one (0: none yet) */
	UInt32 frames;                  /* the frames of the last cycle: the I/O buffer the HAL chose for this device */
	UInt64 cycles_at_start;         /* `cycles' when the first client started (for the line at the stop) */
};

#define MIC_SOURCE              'imic'
/*
 * iOS 26/27 (HAKIOS_IOS27; the identity an iPhone 11, N104): VirtualAudio takes the device "Codec" for the built-in
 * microphone and makes its port of the product's four microphones (bottom, back, front, the second bottom one:
 * 'imic', 'smic', 'fmic', 'lmic', from its transducer database, not from us), whose chains take four channels
 * (Library/Audio/Tunings/N104/VAD: busChannelCounts 4, an AUChannelSelector). A route with more microphones than the
 * codec says it has input channels is refused ("could not get input device"), and the codec says so only through the
 * custom property 'MCCs' (MaxInputChannelCount; 2 when not said). So here the codec has four input channels, each the
 * same samples of the phone's one microphone, declares 'MCCs' with 4, and its data source control has the four and
 * takes any of them as the current ones (VirtualAudio sets all four at once: 16 bytes).
 */
#ifdef HAKIOS_IOS27
#define CODEC_CHANNELS          4
static const UInt32 mic_sources[] = { 'imic', 'smic', 'fmic', 'lmic' };
static const char *const mic_names[] = { "Bottom", "Back", "Front", "Bottom 2" };
#else
#define CODEC_CHANNELS          1
static const UInt32 mic_sources[] = { MIC_SOURCE };
static const char *const mic_names[] = { "Bottom" };
#endif
#define MIC_SOURCES             (sizeof(mic_sources) / sizeof(mic_sources[0]))
/* audio_routes=1: the codec output's data sources (the kernel's HAKIOS_AUDIO_ROUTE_* less one is the index) */
#define OUT_RECEIVER            'rcvr'
#define OUT_HEADPHONES          'hdpn'
static const UInt32 out_sources[] = { OUT_RECEIVER, OUT_HEADPHONES };
static const char *const out_names[] = { "Receiver", "Headphones" };
#define OUT_SOURCES             (sizeof(out_sources) / sizeof(out_sources[0]))
static UInt32 out_selected = OUT_RECEIVER;
static UInt32 out_mute[2];              /* the mute controls' values: headphones, receiver */
static UInt32 mic_selected[MIC_SOURCES] = { MIC_SOURCE };
static UInt32 mic_selected_count = 1;
#define CUSTOM_MAX_INPUT_CHANNELS 'MCCs'        /* the codec's custom property: { "MaxInputChannelCount": N } */
#define CUSTOM_TYPE_PROPERTY_LIST 'plst'        /* kAudioServerPlugInCustomPropertyDataTypeCFPropertyList */

static struct device devices[] = {
	{ .object = OBJECT_SPEAKER, .uid = CFSTR("Speaker"), .output = OBJECT_SPEAKER_OUTPUT, .input = OBJECT_SPEAKER_INPUT,
	  .output_channels = HAKIOS_AUDIO_CHANNELS, .input_channels = 2 },
	{ .object = OBJECT_HAWKING, .uid = CFSTR("Hawking"), .input = OBJECT_HAWKING_INPUT, .input_channels = 1 },
	{ .object = OBJECT_ACTUATOR, .uid = CFSTR("Actuator"), .output = OBJECT_ACTUATOR_OUTPUT, .output_channels = 1 },
	{ .object = OBJECT_CODEC, .uid = CFSTR("Codec"), .input = OBJECT_CODEC_INPUT, .input_channels = CODEC_CHANNELS },
};
#define DEVICES                 (sizeof(devices) / sizeof(devices[0]))

#define TRANSPORT_BUILT_IN      'bltn'
/*
 * The codec's input has data sources, one for each microphone, and the virtual audio device will not
 * take a codec without them (VirtualAudio asks for kAudioDevicePropertyDataSources on its input, and
 * keeps those it knows: 'imic', 'smic', 'fmic', 'lmic', 'tmic', 'umic', 'imi1' to 'imi4'). A plug-in
 * has them as a data source control on the input, which the HAL answers those properties from. There
 * is one microphone here, at the bottom: 'imic', the iPhone's internal (bottom) one.
 */
#define MANUFACTURER            CFSTR("HakiOS")
/* how often a device says where its clock is, in frames: also the largest I/O buffer the HAL will use */
#define TIMESTAMP_PERIOD        16384
#define ACTUATOR_BUFFER_FRAMES  512

static AudioServerPlugInHostRef host;
/*
 * The properties' values. Held only while they are read or changed: the HAL asks for properties while the
 * I/O runs, and nothing slow -- a system call, a line to the log -- is done with it held. The I/O thread
 * never takes a lock (see get_zero_time_stamp()).
 */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* the starts and stops of the devices' I/O, one at a time, with what they open, close and say */
static pthread_mutex_t io_lock = PTHREAD_MUTEX_INITIALIZER;
/* the volume's changes, one at a time, so that the kernel is given them in the order they were made */
static pthread_mutex_t volume_lock = PTHREAD_MUTEX_INITIALIZER;
static int sink = -1;                   /* /dev/hakios-audio */
static Float64 ticks_per_frame;
static UInt64 written, refused;         /* frames since the speaker's I/O started */
static Boolean inactive[OBJECT_LAST + 1];       /* streams the HAL has switched off */
static Float32 volume = 1.0f;           /* the speaker's volume control, 0 to 1 (Darwin sets it once it routes there) */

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

/*
 * The volume control's scale: a straight line of decibels over VOLUME_RANGE_DB. (What is not a number is silence:
 * NaN passes both tests of a clamp, and lround() makes 0 of it -- the loudest the kernel allows.)
 */
static Float32
scalar_to_db(Float32 scalar)
{
	scalar = !(scalar > 0) ? 0 : scalar > 1 ? 1 : scalar;
	return (Float32)(-VOLUME_RANGE_DB * (1.0 - scalar));
}

static Float32
db_to_scalar(Float32 db)
{
	Float32 scalar = (Float32)(1.0 + db / VOLUME_RANGE_DB);

	return !(scalar > 0) ? 0 : scalar > 1 ? 1 : scalar;
}

/* The volume, to the kernel. With volume_lock held. */
static void
volume_to_kernel(Float32 level)
{
	struct hakios_audio_volume v = { (uint32_t)lround(-scalar_to_db(level) * 8), level <= 0 };

	if (sink < 0 || ioctl(sink, HAKIOS_AUDIO_SET_VOLUME, &v) < 0) {
		say("hakios: audio: the volume %.3f could not be given to the kernel (%s)\n", level, strerror(errno));
		return;
	}
	say("hakios: audio: the volume is %.3f: %s%.1f dB under the loudest\n", level, v.muted ? "silence, " : "",
	    v.below / 8.0);
}

/* The device with this object number, or the one this stream belongs to; NULL = neither. */
static struct device *
device_of(AudioObjectID object)
{
	for (unsigned i = 0; i < DEVICES; i++) {
		if (object == devices[i].object || (object != 0 && (object == devices[i].output || object == devices[i].input))) {
			return &devices[i];
		}
	}
	return NULL;
}

/* The one format of a stream: 16-bit samples at HAKIOS_AUDIO_RATE, so many channels. */
static AudioStreamBasicDescription
format_of(AudioObjectID stream)
{
	const struct device *d = device_of(stream);
	UInt32 channels = stream == d->output ? d->output_channels : d->input_channels;

	return (AudioStreamBasicDescription) {
		       .mSampleRate = HAKIOS_AUDIO_RATE, .mFormatID = kAudioFormatLinearPCM,
		       .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		       .mBytesPerPacket = 2 * channels, .mFramesPerPacket = 1, .mBytesPerFrame = 2 * channels,
		       .mChannelsPerFrame = channels, .mBitsPerChannel = 16,
	};
}

static HRESULT
query_interface(void *driver, REFIID uuid, LPVOID *interface)
{
	CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
	Boolean ours = CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);

	CFRelease(requested);
	if (interface == NULL || !ours) {
		return E_NOINTERFACE;
	}
	*interface = driver;            /* one driver, never freed: no counting */
	return S_OK;
}

static ULONG
add_ref(__unused void *driver)
{
	return 1;
}

static ULONG
release(__unused void *driver)
{
	return 1;
}

static void calls_start(void);
static bool routes_on(void);
static bool default_scoped(void);
static UInt64 call_zts, call_will_do, call_start, call_stop;    /* relaxed atomics */

static OSStatus
initialize(__unused AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef the_host)
{
	mach_timebase_info_data_t timebase;

	host = the_host;
	if (routes_on()) {
		for (unsigned i = 0; i < DEVICES; i++) {
			if (devices[i].object == OBJECT_CODEC) {
				devices[i].output = OBJECT_CODEC_OUTPUT;
				devices[i].output_channels = HAKIOS_AUDIO_CHANNELS;
			}
		}
		say("hakios: audio: audio_routes=1: the codec has a stereo output (silence), receiver and headphone data sources, a jack\n");
	}
	mach_timebase_info(&timebase);
	ticks_per_frame = 1e9 * timebase.denom / timebase.numer / HAKIOS_AUDIO_RATE;
	sink = open(HAKIOS_AUDIO_DEVICE, O_WRONLY);
	say("hakios: audio: the speaker is with the HAL (%s: %s)\n", HAKIOS_AUDIO_DEVICE, sink < 0 ? strerror(errno) : "open");
	calls_start();
	return 0;
}

static OSStatus
create_device(__unused AudioServerPlugInDriverRef driver, __unused CFDictionaryRef description,
    __unused const AudioServerPlugInClientInfo *client, __unused AudioObjectID *object)
{
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
destroy_device(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object)
{
	return kAudioHardwareUnsupportedOperationError;
}

/* The kernel's boot-args, read once (kern.bootargs: what the loader gave the kernel). */
static char boot_args_text[1024];
static pthread_once_t boot_args_once = PTHREAD_ONCE_INIT;

static void
boot_args_read(void)
{
	size_t size = sizeof(boot_args_text) - 1;

	if (sysctlbyname("kern.bootargs", boot_args_text, &size, NULL, 0) != 0) {
		boot_args_text[0] = '\0';
	}
	boot_args_text[sizeof(boot_args_text) - 1] = '\0';
}

static const char *
boot_args(void)
{
	pthread_once(&boot_args_once, boot_args_read);
	return boot_args_text;
}

/* audio_routes=1 (the kernel's sysctl hw.audio.routes: 0 or none = the speaker, the microphones and the actuator alone) */
static int routes_flag = -1;

static bool
routes_on(void)
{
	if (routes_flag < 0) {
		int value = 0;
		size_t size = sizeof(value);

		routes_flag = sysctlbyname("hw.audio.routes", &value, &size, NULL, 0) == 0 && value != 0;
	}
	return routes_flag > 0;
}

static int haptic_trace = -1;    /* haptic_trace=1 in the boot-args: the hops' times, in microseconds of mach time as the kernel's now_us() */

static bool
trace_on(void)
{
	if (haptic_trace < 0) {
		const char *args = boot_args();

		haptic_trace = strstr(args, "haptic_trace=1") != NULL;
	}
	return haptic_trace > 0;
}

/*
 * Who does I/O on which device, and what it costs the audio server. On the Mi 9T (logs/012634, a hands-on run) the audio
 * server (audiomxd, which this plug-in lives in) took 1.3 to 2.3 s of a big core's time every 5 s at real-time ("FIX")
 * priority for minutes, crashed on a watchdog of its own (a CoreMedia FigXPC server that did not answer), and did the same
 * again after its restart -- and nothing in the log said which device's I/O was running: only the speaker's start ("playing"),
 * the microphone's and the actuator's first sound were ever said, and the device "Hawking" (the iPhone's flicker sensor
 * input, which the camera's flicker detector records from: H10ISP FlickerDetector in the shared cache) says nothing at all.
 * A run before (logs/235754) gives the price of a running speaker and actuator: about 1 ms of the server's time per I/O
 * cycle of 256 frames -- some 190 cycles a second, 20% of a big core --, nearly all of it in Darwin's own processing chains
 * (the iPhone's speaker and actuator tunings), not here: what this plug-in does in a cycle is a copy and, for the speaker, one
 * write() that never waits.
 *
 * So, unless the boot-args turn it off (below; and nothing of this is said when no I/O runs, as in the scripted runs):
 *   - each device's I/O start and stop is a line, with the client that started it named by its bundle identifier (the HAL
 *     tells us the clients as they come, AddDeviceClient(); the pid it gives is its own proxy's) and, at the stop, how
 *     long it ran, how many cycles and of how many frames -- at most START_LINES of them, then a line that says the rest is
 *     not told (a keyboard's clicks start and stop the speaker once a key)
 *   - while any device's I/O runs, a line every 5 s from a thread of its own (not the real-time one, which no longer
 *     writes to the log at all): each device's cycles and frames a cycle in those 5 s, the audio server's CPU time in
 *     them (getrusage) and how much of it was spent in this plug-in's I/O calls -- which is the part this file could
 *     make cheaper. That line replaces the actuator's "io cycles" line, which the real-time thread wrote itself.
 * audio_report=0: none of these lines, and the five-second thread is not started (the old "io cycles" line, which the actuator's
 * real-time thread wrote, is gone either way).
 */
static int report_on = -1;

static bool
reporting(void)
{
	if (report_on < 0) {
		const char *args = boot_args();

		report_on = strstr(args, "audio_report=0") == NULL;
	}
	return report_on > 0;
}

/* The HAL's clients, as it adds and removes them: their numbers and the bundle identifiers that name them. */
#define CLIENTS                 48
static struct {
	UInt32 id;                      /* 0: a free place */
	AudioObjectID device;
	char bundle[64];
} clients[CLIENTS];
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;

static void
client_name(UInt32 id, AudioObjectID device, char *name, size_t size)
{
	snprintf(name, size, "client %u", (unsigned)id);
	pthread_mutex_lock(&clients_lock);
	for (unsigned i = 0; i < CLIENTS; i++) {
		if (clients[i].id == id && clients[i].device == device) {
			snprintf(name, size, "%s", clients[i].bundle);
			break;
		}
	}
	pthread_mutex_unlock(&clients_lock);
}

/* (haptic_trace=1: which process opens the actuator or the speaker: who plays what) */
static void
client_trace(AudioObjectID object, const AudioServerPlugInClientInfo *client, const char *bundle, bool added)
{
	if ((object == OBJECT_ACTUATOR || object == OBJECT_SPEAKER) && trace_on()) {
		/* (the pid is the audio server's own proxy's, 0: the bundle identifier is what names the program) */
		say("hakios: audio: trace: %s client %s pid %d id %u (%s)\n", object == OBJECT_ACTUATOR ? "actuator" : "speaker",
		    bundle, (int)client->mProcessID, (unsigned)client->mClientID, added ? "add" : "remove");
	}
}

static OSStatus
add_device_client(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, const AudioServerPlugInClientInfo *client)
{
	char bundle[64] = "?";

	if (client == NULL) {
		return 0;
	}
	if (client->mBundleID != NULL) {
		(void)CFStringGetCString(client->mBundleID, bundle, sizeof(bundle), kCFStringEncodingUTF8);
	}
	pthread_mutex_lock(&clients_lock);
	for (unsigned i = 0; i < CLIENTS; i++) {
		/* the same client again takes its own place; a new one the first free (none free: not named, only numbered) */
		if (clients[i].id == client->mClientID && clients[i].device == object) {
			break;
		}
		if (clients[i].id == 0) {
			clients[i].id = client->mClientID;
			clients[i].device = object;
			snprintf(clients[i].bundle, sizeof(clients[i].bundle), "%s", bundle);
			break;
		}
	}
	pthread_mutex_unlock(&clients_lock);
	client_trace(object, client, bundle, true);
	return 0;
}

static OSStatus
remove_device_client(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, const AudioServerPlugInClientInfo *client)
{
	char bundle[64] = "?";

	if (client == NULL) {
		return 0;
	}
	pthread_mutex_lock(&clients_lock);
	for (unsigned i = 0; i < CLIENTS; i++) {
		if (clients[i].id == client->mClientID && clients[i].device == object) {
			snprintf(bundle, sizeof(bundle), "%s", clients[i].bundle);
			clients[i].id = 0;
			break;
		}
	}
	pthread_mutex_unlock(&clients_lock);
	client_trace(object, client, bundle, false);
	return 0;
}

static OSStatus
configuration_change(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt64 action,
    __unused void *info)
{
	return 0;
}

/* A property's value: `size` bytes of it, or a list with nothing in it, or (neither) no such property. */
struct value {
	UInt32 size;
	bool empty;
	bool string;                    /* a CFString: whoever is given it gets a reference of their own */
	union {
		UInt32 words[8];         /* (LIST: the codec's owned objects are 6 with audio_routes=1; the union is 56 bytes anyway) */
		Float64 number;
		Float32 decimal;
		CFStringRef string;
		AudioValueRange range;
		AudioStreamBasicDescription format;
		AudioStreamRangedDescription ranged;
	} u;
};

static struct value
property(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier)
{
	UInt32 selector = address->mSelector, scope = address->mScope;
	const struct device *d = device_of(object);
	struct value v;

	memset(&v, 0, sizeof(v));
#define WORD(x)         (v.u.words[0] = (x), v.size = sizeof(UInt32))
#define LIST(x)         (v.u.words[v.size / sizeof(UInt32)] = (x), v.size += sizeof(UInt32))
#define STRING(x)       (v.u.string = (x), v.string = true, v.size = sizeof(CFStringRef))
#define FLOAT(x)        (v.u.decimal = (x), v.size = sizeof(Float32))
	if (object == OBJECT_SPEAKER_VOLUME) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioLevelControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioVolumeControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_SPEAKER);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioLevelControlPropertyScalarValue:
			FLOAT(volume);
			break;
		case kAudioLevelControlPropertyDecibelValue:
			FLOAT(scalar_to_db(volume));
			break;
		case kAudioLevelControlPropertyDecibelRange:
			v.u.range.mMinimum = -VOLUME_RANGE_DB;
			v.u.range.mMaximum = 0;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			FLOAT(0);       /* (converts what it is given: get_property_data()) */
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_SOURCE) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioSelectorControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioDataSourceControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeInput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioSelectorControlPropertyCurrentItem:
			for (UInt32 i = 0; i < mic_selected_count; i++) {
				LIST(mic_selected[i]);
			}
			break;
		case kAudioSelectorControlPropertyAvailableItems:
			for (UInt32 i = 0; i < MIC_SOURCES; i++) {
				LIST(mic_sources[i]);
			}
			break;
		case kAudioSelectorControlPropertyItemName:
			STRING(CFSTR(""));
			for (UInt32 i = 0; i < MIC_SOURCES && qualifier_size == sizeof(UInt32) && qualifier != NULL; i++) {
				if (*(const UInt32 *)qualifier == mic_sources[i]) {
					static CFStringRef names[MIC_SOURCES];

					if (names[i] == NULL) {
						names[i] = CFStringCreateWithCString(NULL, mic_names[i], kCFStringEncodingUTF8);
					}
					STRING(names[i]);
				}
			}
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_MUTE_HP || object == OBJECT_CODEC_MUTE_REC) {
		if (!routes_on()) {
			return v;
		}
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioBooleanControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioMuteControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(object == OBJECT_CODEC_MUTE_HP ? 1 : 3);
			break;
		case kAudioBooleanControlPropertyValue:
			WORD(out_mute[object == OBJECT_CODEC_MUTE_HP ? 0 : 1]);
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_OUTSRC) {
		if (!routes_on()) {
			return v;
		}
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioSelectorControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioDataSourceControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioSelectorControlPropertyCurrentItem:
			WORD(out_selected);
			break;
		case kAudioSelectorControlPropertyAvailableItems:
			for (UInt32 i = 0; i < OUT_SOURCES; i++) {
				LIST(out_sources[i]);
			}
			break;
		case kAudioSelectorControlPropertyItemName:
			STRING(CFSTR(""));
			for (UInt32 i = 0; i < OUT_SOURCES && qualifier_size == sizeof(UInt32) && qualifier != NULL; i++) {
				if (*(const UInt32 *)qualifier == out_sources[i]) {
					static CFStringRef names[OUT_SOURCES];

					if (names[i] == NULL) {
						names[i] = CFStringCreateWithCString(NULL, out_names[i], kCFStringEncodingUTF8);
					}
					STRING(names[i]);
				}
			}
			break;
		}
		return v;
	}
	if (object != OBJECT_PLUGIN && d == NULL) {
		return v;
	}
	switch (selector) {
	case kAudioObjectPropertyBaseClass:
		WORD(kAudioObjectClassID);
		return v;
	case kAudioObjectPropertyClass:
		WORD(object == OBJECT_PLUGIN ? kAudioPlugInClassID : object == d->object ? kAudioDeviceClassID : kAudioStreamClassID);
		return v;
	case kAudioObjectPropertyOwner:
		WORD(object == OBJECT_PLUGIN ? 0 : object == d->object ? OBJECT_PLUGIN : d->object);
		return v;
	}
	if (object == OBJECT_PLUGIN) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			for (unsigned i = 0; i < DEVICES; i++) {
				LIST(devices[i].object);
			}
			break;
		case kAudioPlugInPropertyBoxList:
			v.empty = true;
			break;
		case kAudioPlugInPropertyTranslateUIDToBox:
			WORD(0);
			break;
		case kAudioPlugInPropertyTranslateUIDToDevice:
			WORD(0);
			for (unsigned i = 0; i < DEVICES; i++) {
				if (qualifier_size == sizeof(CFStringRef) && qualifier != NULL && *(const CFStringRef *)qualifier != NULL &&
				    CFEqual(*(const CFStringRef *)qualifier, devices[i].uid)) {
					WORD(devices[i].object);
				}
			}
			break;
		case kAudioPlugInPropertyResourceBundle:
			STRING(CFSTR(""));
			break;
		}
	} else if (object == d->object) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyName:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			STRING(d->uid);
			break;
		case kAudioDevicePropertyTransportType:
			WORD(TRANSPORT_BUILT_IN);
			break;
		case kAudioDevicePropertyRelatedDevices:
			WORD(d->object);
			break;
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
			WORD(0);
			break;
		case kAudioDevicePropertyDeviceIsAlive:
			WORD(1);
			break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			/* (the codec's output, with audio_routes=1, is no default: system sound stays with the speaker) */
			WORD(default_scoped() && scope == kAudioObjectPropertyScopeInput ? d->object == OBJECT_CODEC :
			    d->output != 0 && d->object != OBJECT_CODEC);
			break;
		case kAudioDevicePropertyDeviceIsRunning:
			WORD(d->running != 0);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			/* the streams of one direction, or of both (and the speaker's volume control, which it owns) */
			if (scope != kAudioObjectPropertyScopeInput && d->output != 0) {
				LIST(d->output);
			}
			if (scope != kAudioObjectPropertyScopeOutput && d->input != 0) {
				LIST(d->input);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_CODEC && scope != kAudioObjectPropertyScopeOutput) {
				LIST(OBJECT_CODEC_SOURCE);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_CODEC && scope != kAudioObjectPropertyScopeInput &&
			    routes_on()) {
				LIST(OBJECT_CODEC_MUTE_HP);
				LIST(OBJECT_CODEC_MUTE_REC);
				LIST(OBJECT_CODEC_OUTSRC);
			}
			v.empty = v.size == 0;
			break;
		case kAudioObjectPropertyControlList:
			if (d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (d->object == OBJECT_CODEC) {
				LIST(OBJECT_CODEC_SOURCE);
				if (routes_on()) {
					LIST(OBJECT_CODEC_MUTE_HP);
					LIST(OBJECT_CODEC_MUTE_REC);
					LIST(OBJECT_CODEC_OUTSRC);
				}
			}
			v.empty = v.size == 0;
			break;
		case kAudioDevicePropertyNominalSampleRate:
			v.u.number = HAKIOS_AUDIO_RATE;
			v.size = sizeof(Float64);
			break;
		case kAudioDevicePropertyBufferFrameSize:
			/* the actuator's cycles are what its signal processing chain costs per cycle, silence or not: 512 frames, not 256 */
			v.u.words[0] = d->object == OBJECT_ACTUATOR ? ACTUATOR_BUFFER_FRAMES : 512;
			v.size = sizeof(UInt32);
			break;
		case kAudioDevicePropertyBufferFrameSizeRange:
			v.u.range.mMinimum = 64;
			v.u.range.mMaximum = TIMESTAMP_PERIOD;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			v.u.range.mMinimum = v.u.range.mMaximum = HAKIOS_AUDIO_RATE;
			v.size = sizeof(AudioValueRange);
			break;
#ifdef HAKIOS_IOS27
		case 'cust':                    /* kAudioObjectPropertyCustomPropertyInfoList: the codec's 'MCCs' */
			if (d->object == OBJECT_CODEC) {
				v.u.words[0] = CUSTOM_MAX_INPUT_CHANNELS;
				v.u.words[1] = CUSTOM_TYPE_PROPERTY_LIST;
				v.u.words[2] = 0;       /* no qualifier */
				v.size = 3 * sizeof(UInt32);
			} else {
				v.empty = true;
			}
			break;
		case CUSTOM_MAX_INPUT_CHANNELS:
			if (d->object == OBJECT_CODEC) {
				static CFDictionaryRef channels;

				if (channels == NULL) {
					int n = CODEC_CHANNELS;
					CFNumberRef count = CFNumberCreate(NULL, kCFNumberIntType, &n);
					const void *key = CFSTR("MaxInputChannelCount"), *value = count;

					channels = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
					CFRelease(count);
				}
				STRING((CFStringRef)channels);  /* (a property list given with a reference of its own, as a string is) */
			}
			break;
#endif
		case kAudioDevicePropertyJackIsConnected:
			/* (VirtualAudio's headphones port: the property is the jack; nothing is ever plugged in) */
			if (d->object == OBJECT_CODEC && scope == kAudioObjectPropertyScopeOutput && routes_on()) {
				WORD(0);
			}
			break;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			v.u.words[0] = 1;
			v.u.words[1] = 2;
			v.size = 2 * sizeof(UInt32);
			break;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			WORD(TIMESTAMP_PERIOD);
			break;
		}
	} else {
		switch (selector) {
		case kAudioStreamPropertyIsActive:
			WORD(!inactive[object]);
			break;
		case kAudioStreamPropertyDirection:
			WORD(object == d->input);
			break;
		case kAudioStreamPropertyTerminalType:
			WORD(object == d->input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
			break;
		case kAudioStreamPropertyStartingChannel:
			WORD(1);
			break;
		case kAudioStreamPropertyLatency:
			WORD(0);
			break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			v.u.format = format_of(object);
			v.size = sizeof(AudioStreamBasicDescription);
			break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			v.u.ranged.mFormat = format_of(object);
			v.u.ranged.mSampleRateRange.mMinimum = v.u.ranged.mSampleRateRange.mMaximum = HAKIOS_AUDIO_RATE;
			v.size = sizeof(AudioStreamRangedDescription);
			break;
		}
	}
#undef WORD
#undef LIST
#undef STRING
#undef FLOAT
	return v;
}

/*
 * audio_defscope=0: the old answer to 'dflt'/'sflt' (CanBeDefaultDevice): whatever the scope, "yes" for a device that has an
 * output stream -- so the only default-input candidate was the speaker's silent dummy input, and the codec (the real
 * microphone) and Hawking said "no". The new one (default) answers for the scope asked: in the input scope only the codec,
 * the one real input (the speaker's input and Hawking's are silent dummies), so nothing records from silence by default; the
 * output and global scopes are as before. (One of the suspects of audiomxd's real-time "FIX" burn with no I/O line in the
 * log: logs/145752, 142825, 153014. Watch for an unexpected "the microphone is listened to" line: a recorder that now starts
 * the codec by default.)
 */
static int defscope_on = -1;

static bool
default_scoped(void)
{
	if (defscope_on < 0) {
		const char *args = boot_args();

		defscope_on = strstr(args, "audio_defscope=0") == NULL;
	}
	return defscope_on > 0;
}

/*
 * audio_calls=0: no call counting and no thread for it. Otherwise (default) every HAL call into this plug-in is counted
 * (property has/size/get/set per object, selector and scope; GetZeroTimeStamp; StartIO/StopIO; WillDoIOOperation) and
 * a thread of its own wakes every CALLS_SECONDS and says
 *   hakios: audio: calls in 5 s: N property (top: object 'sel' scope 'sco' kind xN, ...), zts N, will-do N, start N stop N
 * only when a window is busy: more than CALLS_PROPS property calls, or CALLS_IO of the others, so that a quiet audio server
 * says nothing. (The property lines "asked of object" are told once each: they never showed how often.)
 * The counts take a mutex only in the property calls, which are not real-time; the real-time calls use relaxed atomics.
 */
#define CALLS_SECONDS           5
#define CALLS_PROPS             200
#define CALLS_IO                3000
#define CALLS_SLOTS             128
#define CALLS_TOP               6
enum { CALL_HAS, CALL_SIZE, CALL_GET, CALL_SET };
static const char *const call_kinds[] = { "has", "size", "get", "set" };
static struct { UInt32 object, selector, scope, kind; UInt64 count; } call_slots[CALLS_SLOTS];
static unsigned call_used;
static UInt64 call_overflow;
static pthread_mutex_t calls_lock = PTHREAD_MUTEX_INITIALIZER;
static int calls_on = -1;

static bool
calling(void)
{
	if (calls_on < 0) {
		const char *args = boot_args();

		calls_on = strstr(args, "audio_calls=0") == NULL;
	}
	return calls_on > 0;
}

static void
call_note(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 kind)
{
	if (address == NULL || !calling()) {
		return;
	}
	pthread_mutex_lock(&calls_lock);
	for (unsigned i = 0; i <= call_used; i++) {
		if (i == call_used) {
			if (i < CALLS_SLOTS) {
				call_slots[i].object = object;
				call_slots[i].selector = address->mSelector;
				call_slots[i].scope = address->mScope;
				call_slots[i].kind = kind;
				call_slots[i].count = 1;
				call_used++;
			} else {
				call_overflow++;
			}
			break;
		}
		if (call_slots[i].object == object && call_slots[i].selector == address->mSelector &&
		    call_slots[i].scope == address->mScope && call_slots[i].kind == kind) {
			call_slots[i].count++;
			break;
		}
	}
	pthread_mutex_unlock(&calls_lock);
}

static void *
calls_reporter(__unused void *unused)
{
	static UInt64 before[CALLS_SLOTS];
	UInt64 zts0 = 0, will0 = 0, start0 = 0, stop0 = 0, over0 = 0;

	for (;;) {
		struct timespec t = { CALLS_SECONDS, 0 };
		UInt64 delta[CALLS_SLOTS], props = 0, zts, will, start, stop, over;
		unsigned used;
		char line[400];
		int n;

		while (nanosleep(&t, &t) != 0 && errno == EINTR) {
		}
		if (!calling()) {
			return NULL;
		}
		pthread_mutex_lock(&calls_lock);
		used = call_used;
		for (unsigned i = 0; i < used; i++) {
			delta[i] = call_slots[i].count - before[i];
			before[i] = call_slots[i].count;
			props += delta[i];
		}
		over = call_overflow - over0;
		over0 = call_overflow;
		props += over;
		zts = __atomic_load_n(&call_zts, __ATOMIC_RELAXED);
		will = __atomic_load_n(&call_will_do, __ATOMIC_RELAXED);
		start = __atomic_load_n(&call_start, __ATOMIC_RELAXED);
		stop = __atomic_load_n(&call_stop, __ATOMIC_RELAXED);
		if (props > CALLS_PROPS || zts - zts0 > CALLS_IO || will - will0 > CALLS_IO || start - start0 > 20 ||
		    stop - stop0 > 20) {
			/* (the counts first: a line too long for the buffer loses the end of its top list, never the counts) */
			n = snprintf(line, sizeof(line), "hakios: audio: calls in %d s: zts %llu will-do %llu start %llu stop %llu, "
			    "%llu property (top:", CALLS_SECONDS, (unsigned long long)(zts - zts0), (unsigned long long)(will - will0),
			    (unsigned long long)(start - start0), (unsigned long long)(stop - stop0), (unsigned long long)props);
			for (unsigned k = 0; k < CALLS_TOP && n > 0 && n < (int)sizeof(line); k++) {
				unsigned best = used;

				for (unsigned i = 0; i < used; i++) {
					if (delta[i] != 0 && (best == used || delta[i] > delta[best])) {
						best = i;
					}
				}
				if (best == used) {
					break;
				}
				n += snprintf(line + n, sizeof(line) - (size_t)n, "%s obj %u '%c%c%c%c' scope '%c%c%c%c' %s x%llu",
				    k != 0 ? "," : "", (unsigned)call_slots[best].object, (int)(call_slots[best].selector >> 24 & 0xff),
				    (int)(call_slots[best].selector >> 16 & 0xff), (int)(call_slots[best].selector >> 8 & 0xff),
				    (int)(call_slots[best].selector & 0xff), (int)(call_slots[best].scope >> 24 & 0xff),
				    (int)(call_slots[best].scope >> 16 & 0xff), (int)(call_slots[best].scope >> 8 & 0xff),
				    (int)(call_slots[best].scope & 0xff), call_kinds[call_slots[best].kind & 3],
				    (unsigned long long)delta[best]);
				delta[best] = 0;
			}
			if (n < 0) {
				n = 0;
			}
			if (n > (int)sizeof(line) - 3) {
				n = (int)sizeof(line) - 3;
			}
			memcpy(line + n, ")\n", 3);
			n += 2;
		} else {
			n = -1;
		}
		pthread_mutex_unlock(&calls_lock);
		/* (said with no lock held: a property call never waits behind the log) */
		if (n > 0) {
			(void)write(2, line, (size_t)n);      /* (not say(): its buffer is shorter than this line) */
		}
		zts0 = zts;
		will0 = will;
		start0 = start;
		stop0 = stop;
	}
	return NULL;
}

static void
calls_start(void)
{
	pthread_t thread;
	pthread_attr_t attr;

	/* (the boot-args are read by the thread, after its first sleep: Initialize() must not be the first to read them) */
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_create(&thread, &attr, calls_reporter, NULL);
	pthread_attr_destroy(&attr);
}

/*
 * What the HAL (or the virtual audio device through it) asks of an object that it does not have,
 * the first times for each object, selector and scope: what a device it will not take may lack.
 */
#define UNKNOWN_TOLD            256
static UInt32 unknown_told[UNKNOWN_TOLD][3];
static unsigned unknown_count;
/*
 * (the HAL asks from several threads at once: two at the last free place both took it, the second one past
 * the end. Never taken by the I/O thread, which asks for no property)
 */
static pthread_mutex_t unknown_lock = PTHREAD_MUTEX_INITIALIZER;

static void
unknown(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
	UInt32 s = address->mSelector, c = address->mScope;
	bool told = false;

	pthread_mutex_lock(&unknown_lock);
	for (unsigned i = 0; i < unknown_count && !told; i++) {
		told = unknown_told[i][0] == object && unknown_told[i][1] == s && unknown_told[i][2] == c;
	}
	if (!told && unknown_count < UNKNOWN_TOLD) {
		unknown_told[unknown_count][0] = object;
		unknown_told[unknown_count][1] = s;
		unknown_told[unknown_count][2] = c;
		unknown_count++;
	} else {
		told = true;
	}
	pthread_mutex_unlock(&unknown_lock);
	if (told) {
		return;
	}
	say("hakios: audio: asked of object %u (%s) what it does not have: '%c%c%c%c' (%#x), scope '%c%c%c%c', element %u\n",
	    (unsigned)object, device_of(object) ? CFStringGetCStringPtr(device_of(object)->uid, kCFStringEncodingUTF8) : "-",
	    (int)(s >> 24 & 0xff), (int)(s >> 16 & 0xff), (int)(s >> 8 & 0xff), (int)(s & 0xff), (unsigned)s,
	    (int)(c >> 24 & 0xff), (int)(c >> 16 & 0xff), (int)(c >> 8 & 0xff), (int)(c & 0xff), (unsigned)address->mElement);
}

/*
 * audio_codec_log=1 or audio_routes=1: every HasProperty, GetPropertyData and SetPropertyData the HAL makes on the codec (its device,
 * streams and controls), once for each object, selector, scope, element and kind (a set also for each value's first words), as
 *   hakios: audio: codec get object 9 'ctrl' scope 'glob' element 0: ok, 20 bytes
 * so that a run's log says which output controls and data sources VirtualAudio probes for the receiver and headphones ports.
 * At most CODEC_LOG_LINES lines; none of it on the I/O thread, which asks for no property.
 */
#define CODEC_LOG_SLOTS         512
#define CODEC_LOG_LINES         400
static struct { UInt32 key[7]; } codec_logged[CODEC_LOG_SLOTS];
static unsigned codec_logged_count, codec_log_lines;
static pthread_mutex_t codec_log_lock = PTHREAD_MUTEX_INITIALIZER;
static int codec_log_flag = -1;

static bool
codec_logging(void)
{
	if (codec_log_flag < 0) {
		const char *args = boot_args();

		codec_log_flag = strstr(args, "audio_codec_log=1") != NULL || routes_on();
	}
	return codec_log_flag > 0;
}

static bool
codec_object(AudioObjectID object)
{
	return object == OBJECT_CODEC || object == OBJECT_CODEC_INPUT || object == OBJECT_CODEC_OUTPUT || object == OBJECT_CODEC_SOURCE ||
	       object == OBJECT_CODEC_MUTE_HP || object == OBJECT_CODEC_MUTE_REC || object == OBJECT_CODEC_OUTSRC;
}

/* `kind`: "has", "get" or "set"; `what`: how it went; `data`/`size`: a set's value */
static void
codec_log(const char *kind, AudioObjectID object, const AudioObjectPropertyAddress *address, const char *what, const void *data,
    UInt32 size)
{
	UInt32 key[7] = { (UInt32)kind[0], object, 0, 0, 0, 0, 0 };
	UInt32 words[4] = { 0, 0, 0, 0 };
	bool told = false, last = false;
	char line[320];
	int n;

	if (address == NULL || !codec_object(object) || !codec_logging()) {
		return;
	}
	key[2] = address->mSelector;
	key[3] = address->mScope;
	key[4] = address->mElement;
	if (data != NULL) {
		memcpy(words, data, size < sizeof(words) ? size : sizeof(words));
		key[5] = words[0];
		key[6] = size;
	}
	pthread_mutex_lock(&codec_log_lock);
	for (unsigned i = 0; i < codec_logged_count && !told; i++) {
		told = memcmp(codec_logged[i].key, key, sizeof(key)) == 0;
	}
	if (!told) {
		if (codec_logged_count < CODEC_LOG_SLOTS && codec_log_lines < CODEC_LOG_LINES) {
			memcpy(codec_logged[codec_logged_count++].key, key, sizeof(key));
			last = ++codec_log_lines == CODEC_LOG_LINES;
		} else {
			told = true;
		}
	}
	pthread_mutex_unlock(&codec_log_lock);
	if (told) {
		return;
	}
	n = snprintf(line, sizeof(line), "hakios: audio: codec %s object %u '%c%c%c%c' scope '%c%c%c%c' element %u: %s", kind,
	    (unsigned)object, (int)(address->mSelector >> 24 & 0xff), (int)(address->mSelector >> 16 & 0xff),
	    (int)(address->mSelector >> 8 & 0xff), (int)(address->mSelector & 0xff), (int)(address->mScope >> 24 & 0xff),
	    (int)(address->mScope >> 16 & 0xff), (int)(address->mScope >> 8 & 0xff), (int)(address->mScope & 0xff),
	    (unsigned)address->mElement, what);
	if (n > 0 && n < (int)sizeof(line) && data != NULL) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, ", %u bytes: %#x %#x %#x %#x", (unsigned)size, (unsigned)words[0],
		    (unsigned)words[1], (unsigned)words[2], (unsigned)words[3]);
	}
	if (n > 0 && n < (int)sizeof(line)) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, "%s\n", last ? " (the codec lines stop here)" : "");
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
		line[n - 1] = '\n';
	}
	if (n > 0) {
		(void)write(2, line, (size_t)n);      /* (not say(): its buffer is shorter than this line) */
	}
}

/* (the HAL's calls log; this plug-in's own, from the other property calls, do not) */
static Boolean
has_property_quiet(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
	struct value v;

	if (address == NULL) {
		return false;
	}
	call_note(object, address, CALL_HAS);
	v = property(object, address, 0, NULL);
	if (v.size == 0 && !v.empty) {
		unknown(object, address);
	}
	return v.size != 0 || v.empty;
}

static Boolean
has_property(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address)
{
	Boolean has = has_property_quiet(object, address);

	if (address != NULL) {
		codec_log("has", object, address, has ? "yes" : "no", NULL, 0);
	}
	return has;
}

static OSStatus
is_property_settable(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address, Boolean *settable)
{
	const struct device *d = device_of(object);

	if (address == NULL || settable == NULL || !has_property_quiet(object, address)) {
		return kAudioHardwareUnknownPropertyError;
	}
	/* the rate and the formats can be "set", to the ones there are; the volume can be set */
	if (object == OBJECT_SPEAKER_VOLUME) {
		*settable = address->mSelector == kAudioLevelControlPropertyScalarValue ||
		    address->mSelector == kAudioLevelControlPropertyDecibelValue;
	} else if (object == OBJECT_CODEC_SOURCE || object == OBJECT_CODEC_OUTSRC) {
		*settable = address->mSelector == kAudioSelectorControlPropertyCurrentItem;
	} else if (object == OBJECT_CODEC_MUTE_HP || object == OBJECT_CODEC_MUTE_REC) {
		*settable = address->mSelector == kAudioBooleanControlPropertyValue;
	} else if (object == OBJECT_PLUGIN) {
		*settable = false;
	} else if (object == d->object) {
		*settable = address->mSelector == kAudioDevicePropertyNominalSampleRate;
	} else {
		*settable = address->mSelector == kAudioStreamPropertyIsActive ||
		    address->mSelector == kAudioStreamPropertyVirtualFormat || address->mSelector == kAudioStreamPropertyPhysicalFormat;
	}
	return 0;
}

static OSStatus
get_property_data_size(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 *size)
{
	if (address == NULL || size == NULL || !has_property_quiet(object, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	call_note(object, address, CALL_SIZE);
	*size = property(object, address, qualifier_size, qualifier).size;
	return 0;
}

static OSStatus
get_property_data_inner(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 room, UInt32 *size,
    void *data)
{
	struct value v;

	if (address == NULL || size == NULL || data == NULL || !has_property_quiet(object, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	if (object == OBJECT_SPEAKER_VOLUME && (address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ||
	    address->mSelector == kAudioLevelControlPropertyConvertDecibelsToScalar)) {
		/* what is in the buffer, converted where it is */
		if (room < sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		*(Float32 *)data = address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ?
		    scalar_to_db(*(Float32 *)data) : db_to_scalar(*(Float32 *)data);
		*size = sizeof(Float32);
		return 0;
	}
	call_note(object, address, CALL_GET);
	pthread_mutex_lock(&lock);
	v = property(object, address, qualifier_size, qualifier);
	pthread_mutex_unlock(&lock);
	if (v.size > room) {
		/* a list may be asked for in part; anything else must fit */
		if (address->mSelector != kAudioObjectPropertyOwnedObjects && address->mSelector != kAudioDevicePropertyStreams &&
		    address->mSelector != kAudioPlugInPropertyDeviceList) {
			return kAudioHardwareBadPropertySizeError;
		}
		v.size = room - room % sizeof(UInt32);
	}
	memcpy(data, &v.u, v.size);
	if (v.string) {
		CFRetain(v.u.string);
	}
	*size = v.size;
	return 0;
}

static void route_data_source_changed(void);

static OSStatus
set_property_data_inner(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, __unused UInt32 qualifier_size, __unused const void *qualifier, UInt32 size,
    const void *data)
{
	Boolean settable = false;

	call_note(object, address, CALL_SET);

	if (address == NULL || data == NULL || is_property_settable(driver, object, client, address, &settable) != 0) {
		return kAudioHardwareUnknownPropertyError;
	}
	if (!settable) {
		return kAudioHardwareIllegalOperationError;
	}
	if (object == OBJECT_SPEAKER_VOLUME) {
		AudioObjectPropertyAddress changed[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0 },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, 0 },
		};
		Float32 wanted;

		if (size != sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		wanted = *(const Float32 *)data;
		wanted = address->mSelector == kAudioLevelControlPropertyDecibelValue ? db_to_scalar(wanted) :
		    !(wanted > 0) ? 0 : wanted > 1 ? 1 : wanted;
		pthread_mutex_lock(&volume_lock);
		pthread_mutex_lock(&lock);
		volume = wanted;
		pthread_mutex_unlock(&lock);
		volume_to_kernel(wanted);
		pthread_mutex_unlock(&volume_lock);
		if (host != NULL) {
			host->PropertiesChanged(host, OBJECT_SPEAKER_VOLUME, 2, changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_SOURCE) {
		/* one or more of the microphones listed (VirtualAudio sets all of a port's at once); all of them are the one there is */
		const UInt32 *items = data, count = size / sizeof(UInt32);
		AudioObjectPropertyAddress changed = { kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, 0 };

		if (size == 0 || size % sizeof(UInt32) != 0 || count > MIC_SOURCES) {
			return kAudioHardwareBadPropertySizeError;
		}
		for (UInt32 i = 0; i < count; i++) {
			bool known = false;

			for (UInt32 j = 0; j < MIC_SOURCES; j++) {
				known = known || items[i] == mic_sources[j];
			}
			if (!known) {
				return kAudioHardwareIllegalOperationError;
			}
		}
		pthread_mutex_lock(&lock);
		memcpy(mic_selected, items, size);
		mic_selected_count = count;
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			host->PropertiesChanged(host, OBJECT_CODEC_SOURCE, 1, &changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_MUTE_HP || object == OBJECT_CODEC_MUTE_REC) {
		AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, 0 };

		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		pthread_mutex_lock(&lock);
		out_mute[object == OBJECT_CODEC_MUTE_HP ? 0 : 1] = *(const UInt32 *)data != 0;
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			host->PropertiesChanged(host, object, 1, &changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_OUTSRC) {
		/* the receiver or the headphones (VirtualAudio sets the one of its port); anything else is refused */
		const UInt32 *items = data;
		AudioObjectPropertyAddress changed = { kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, 0 };
		bool known = false;

		if (size == 0 || size % sizeof(UInt32) != 0 || size > sizeof(UInt32) * OUT_SOURCES) {
			return kAudioHardwareBadPropertySizeError;
		}
		for (UInt32 j = 0; j < OUT_SOURCES; j++) {
			known = known || items[0] == out_sources[j];
		}
		if (!known) {
			return kAudioHardwareIllegalOperationError;
		}
		pthread_mutex_lock(&lock);
		out_selected = items[0];
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			host->PropertiesChanged(host, OBJECT_CODEC_OUTSRC, 1, &changed);
		}
		route_data_source_changed();
		return 0;
	}
	if (address->mSelector == kAudioStreamPropertyIsActive) {
		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		pthread_mutex_lock(&lock);
		inactive[object] = *(const UInt32 *)data == 0;
		pthread_mutex_unlock(&lock);
		return 0;
	}
	if (address->mSelector == kAudioDevicePropertyNominalSampleRate) {
		return size == sizeof(Float64) && *(const Float64 *)data == HAKIOS_AUDIO_RATE ? 0 : kAudioDeviceUnsupportedFormatError;
	}
	/* a format: the one we have, or nothing */
	if (size != sizeof(AudioStreamBasicDescription)) {
		return kAudioHardwareBadPropertySizeError;
	} else {
		const AudioStreamBasicDescription *wanted = data, format = format_of(object);

		return wanted->mSampleRate == format.mSampleRate && wanted->mFormatID == format.mFormatID &&
		       wanted->mChannelsPerFrame == format.mChannelsPerFrame && wanted->mBitsPerChannel == format.mBitsPerChannel &&
		       (wanted->mFormatFlags & kAudioFormatFlagIsSignedInteger) ? 0 : kAudioDeviceUnsupportedFormatError;
	}
}

static OSStatus
get_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 room, UInt32 *size,
    void *data)
{
	OSStatus status = get_property_data_inner(driver, object, client, address, qualifier_size, qualifier, room, size, data);

	if (address != NULL && codec_object(object) && codec_logging()) {
		char what[48];

		if (status == 0) {
			snprintf(what, sizeof(what), "ok, %u bytes", size != NULL ? (unsigned)*size : 0u);
		} else {
			snprintf(what, sizeof(what), "error '%c%c%c%c'", (int)(status >> 24 & 0xff), (int)(status >> 16 & 0xff),
			    (int)(status >> 8 & 0xff), (int)(status & 0xff));
		}
		codec_log("get", object, address, what, NULL, 0);
	}
	return status;
}

static OSStatus
set_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 size, const void *data)
{
	OSStatus status = set_property_data_inner(driver, object, client, address, qualifier_size, qualifier, size, data);

	if (address != NULL && data != NULL && codec_object(object) && codec_logging()) {
		char what[48];

		if (status == 0) {
			snprintf(what, sizeof(what), "ok");
		} else {
			snprintf(what, sizeof(what), "error '%c%c%c%c'", (int)(status >> 24 & 0xff), (int)(status >> 16 & 0xff),
			    (int)(status >> 8 & 0xff), (int)(status & 0xff));
		}
		codec_log("set", object, address, what, data, size);
	}
	return status;
}

/*
 * The microphone (the device "Codec"): /dev/hakios-mic is open while the input runs, and the kernel
 * listens only while it is open. A read gives what has come and never waits; what it does not
 * give is silence. Said when it starts and stops, with how much came.
 */
static int mic = -1;
static UInt64 mic_frames, mic_heard, mic_short;
static UInt64 mic_first;                /* the frames asked for before the first samples came (said at the stop) */
static int mic_peak;
/*
 * The level of what the kernel gave (the I/O thread adds to these and says nothing; codec_close() says it): the sum of the squares
 * of every sample heard, and of the current second of them, whose rms the loudest second keeps.
 */
static double mic_squares, mic_second_squares, mic_loudest_rms;
static UInt64 mic_second_n;

/* 20 log10(v / 32768): what a sample of size v is in dBFS (-99.9 for silence) */
static double
mic_dbfs(double v)
{
	return v > 0 ? 20 * log10(v / 32768.0) : -99.9;
}

static void
codec_open(void)
{
	mic = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
	mic_frames = mic_heard = mic_short = mic_first = 0;
	mic_peak = 0;
	mic_squares = mic_second_squares = mic_loudest_rms = 0;
	mic_second_n = 0;
	say("hakios: audio: the microphone is listened to (/dev/hakios-mic: %s)\n", mic < 0 ? strerror(errno) : "open");
}

static void
codec_close(void)
{
	/* (rms over every sample heard, and the loudest whole second's; a recording shorter than a second has only the first) */
	double rms = mic_heard > 0 ? sqrt(mic_squares / (double)mic_heard) : 0;

	if (mic_loudest_rms == 0 && mic_second_n > 0) {
		mic_loudest_rms = sqrt(mic_second_squares / (double)mic_second_n);
	}
	say("hakios: audio: the microphone stops: %llu.%02llu s asked for, %llu.%02llu s of it from the kernel (peak %d of 32768 = %.1f dBFS, "
	    "rms %.0f = %.1f dBFS, loudest second rms %.0f = %.1f dBFS), %llu reads short\n", mic_frames / HAKIOS_AUDIO_RATE,
	    mic_frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, mic_heard / HAKIOS_AUDIO_RATE,
	    mic_heard % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, mic_peak, mic_dbfs(mic_peak), rms, mic_dbfs(rms),
	    mic_loudest_rms, mic_dbfs(mic_loudest_rms), mic_short);
	if (mic_heard > 0) {
		say("hakios: audio: the microphone's first samples were %llu.%02llu s after the input started\n",
		    mic_first / HAKIOS_AUDIO_RATE, mic_first % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE);
	}
	if (mic >= 0) {
		close(mic);
	}
	mic = -1;
}

static void
codec_read_mono(int16_t *samples, UInt32 frames)
{
	ssize_t got = mic >= 0 ? read(mic, samples, (size_t)frames * 2) : -1;
	UInt32 have = got > 0 ? (UInt32)got / 2 : 0;

	/* (said when the input stops: this is the I/O thread, which must not wait on the log) */
	if (have > 0 && mic_heard == 0) {
		mic_first = mic_frames;
	}
	for (UInt32 i = 0; i < have; i++) {
		int v = samples[i] < 0 ? -samples[i] : samples[i];

		mic_peak = v > mic_peak ? v : mic_peak;
		mic_squares += (double)samples[i] * samples[i];
		mic_second_squares += (double)samples[i] * samples[i];
		if (++mic_second_n >= HAKIOS_AUDIO_RATE) {
			double second_rms = sqrt(mic_second_squares / (double)mic_second_n);

			mic_loudest_rms = second_rms > mic_loudest_rms ? second_rms : mic_loudest_rms;
			mic_second_squares = 0;
			mic_second_n = 0;
		}
	}
	if (have < frames) {
		memset(samples + have, 0, (size_t)(frames - have) * 2);
		mic_short += mic_heard > 0;
	}
	mic_frames += frames;
	mic_heard += have;
}

/* the codec's input: the microphone's samples in each of its CODEC_CHANNELS channels */
static void
codec_read(int16_t *samples, UInt32 frames)
{
#if CODEC_CHANNELS > 1
	static int16_t mono[4096];

	for (UInt32 done = 0; done < frames;) {
		UInt32 n = frames - done < 4096 ? frames - done : 4096;

		codec_read_mono(mono, n);
		for (UInt32 i = 0; i < n; i++) {
			for (UInt32 c = 0; c < CODEC_CHANNELS; c++) {
				samples[(done + i) * CODEC_CHANNELS + c] = mono[i];
			}
		}
		done += n;
	}
#else
	codec_read_mono(samples, frames);
#endif
}

static void haptic_open(void);
static void haptic_stopped(void);
static uint64_t mach_us(uint64_t t);

/* ---- who runs I/O, and what it costs (see reporting()) ---------------------------------------------- */

#define START_LINES             300     /* the I/O starts and stops told, in all, before they are only counted */
#define REPORT_SECONDS          5
static unsigned start_lines;            /* with io_lock held */
static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t report_wake = PTHREAD_COND_INITIALIZER;
static unsigned devices_running;        /* with report_lock held: devices whose I/O runs */
static bool reporter_started;           /* with report_lock held */
static UInt64 own_ticks;                /* mach time spent in do_io_operation(), all devices (relaxed atomics) */

static uint64_t
cpu_us(void)
{
	struct rusage ru;

	if (getrusage(RUSAGE_SELF, &ru) != 0) {
		return 0;
	}
	return (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000 + (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

static const char *
device_name(const struct device *d)
{
	return d->object == OBJECT_SPEAKER ? "Speaker" : d->object == OBJECT_HAWKING ? "Hawking" :
	       d->object == OBJECT_ACTUATOR ? "Actuator" : "Codec";
}

/*
 * The five-second report: asleep on report_wake while no device's I/O runs, a line every REPORT_SECONDS while one does
 * (and one more for the window in which the last stopped). Its own cost: a wake every 5 s while audio plays, nothing
 * otherwise. Where a window's counts start from is set by the start that ends an idle stretch (io_told()), so that the
 * cycles run before this thread is first scheduled are in its first line.
 */
static bool report_idle = true;         /* with report_lock held: no window open */
static UInt64 report_cycles[DEVICES], report_own;      /* with report_lock held: the counts at the window's start */
static uint64_t report_cpu, report_at;

static void
report_window_open(void)
{
	for (unsigned i = 0; i < DEVICES; i++) {
		report_cycles[i] = __atomic_load_n(&devices[i].cycles, __ATOMIC_RELAXED);
	}
	report_own = __atomic_load_n(&own_ticks, __ATOMIC_RELAXED);
	report_cpu = cpu_us();
	report_at = mach_absolute_time();
	report_idle = false;
}

static void *
io_reporter(__unused void *unused)
{
	pthread_mutex_lock(&report_lock);
	for (;;) {
		struct timeval tv;
		struct timespec until;
		char line[320];
		int n;
		uint64_t now, cpu, own, cpu_before, at;
		UInt64 before[DEVICES];
		bool any = false;

		while (report_idle) {
			pthread_cond_wait(&report_wake, &report_lock);
		}
		gettimeofday(&tv, NULL);
		until.tv_sec = tv.tv_sec + REPORT_SECONDS;
		until.tv_nsec = (long)tv.tv_usec * 1000;
		while (pthread_cond_timedwait(&report_wake, &report_lock, &until) == 0) {
			/* (woken by a start or a stop: the window is still five seconds; any error ends the wait) */
		}
		memcpy(before, report_cycles, sizeof(before));
		own = report_own;
		cpu_before = report_cpu;
		at = report_at;
		report_window_open();
		report_idle = devices_running == 0;
		pthread_mutex_unlock(&report_lock);

		now = report_at;
		cpu = report_cpu;
		own = report_own - own;
		n = snprintf(line, sizeof(line), "hakios: audio: in %llu ms:", (unsigned long long)(mach_us(now - at) / 1000));
		for (unsigned i = 0; i < DEVICES && n > 0 && n < (int)sizeof(line); i++) {
			UInt64 c = report_cycles[i] - before[i];

			if (c != 0) {
				any = true;
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %llu cycles of %u frames,", device_name(&devices[i]),
				    (unsigned long long)c, (unsigned)__atomic_load_n(&devices[i].frames, __ATOMIC_RELAXED));
			}
		}
		if (any && n > 0 && n < (int)sizeof(line)) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " the audio server's CPU %llu ms, %llu us of it in this plug-in's I/O\n",
			    (unsigned long long)((cpu - cpu_before) / 1000), (unsigned long long)mach_us(own));
			if (n > (int)sizeof(line) - 1) {
				n = (int)sizeof(line) - 1;
				line[n - 1] = '\n';
			}
			(void)write(2, line, (size_t)n);      /* (not say(): its buffer is shorter than this line) */
		}
		pthread_mutex_lock(&report_lock);
	}
	return NULL;
}

/* A device's I/O has started or stopped (with io_lock held): the line, and the report woken or started. */
static void
io_told(struct device *d, bool started, UInt32 client)
{
	char name[64];

	if (!reporting()) {
		return;
	}
	if (start_lines < START_LINES) {
		client_name(client, d->object, name, sizeof(name));
		if (started) {
			say("hakios: audio: %s I/O starts (%s)\n", device_name(d), name);
		} else {
			UInt64 cycles = __atomic_load_n(&d->cycles, __ATOMIC_RELAXED) - d->cycles_at_start;
			uint64_t ran = mach_us(mach_absolute_time() - __atomic_load_n(&d->anchor, __ATOMIC_ACQUIRE));

			say("hakios: audio: %s I/O stops after %llu.%02llu s, %llu cycles of %u frames (%s)\n", device_name(d),
			    (unsigned long long)(ran / 1000000), (unsigned long long)(ran % 1000000 / 10000), (unsigned long long)cycles,
			    (unsigned)__atomic_load_n(&d->frames, __ATOMIC_RELAXED), name);
		}
	} else if (start_lines == START_LINES) {
		say("hakios: audio: %u I/O starts and stops told: the rest are not (the five-second lines go on)\n", START_LINES);
	}
	start_lines += start_lines <= START_LINES;

	pthread_mutex_lock(&report_lock);
	devices_running = started ? devices_running + 1 : devices_running - (devices_running > 0);
	if (started && report_idle) {
		report_window_open();
	}
	if (!reporter_started) {
		pthread_t thread;
		pthread_attr_t attr;

		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		reporter_started = pthread_create(&thread, &attr, io_reporter, NULL) == 0;
		pthread_attr_destroy(&attr);
	}
	pthread_cond_broadcast(&report_wake);
	pthread_mutex_unlock(&report_lock);
}

/*
 * audio_routes=1: where the codec's output goes, told to the kernel (HAKIOS_AUDIO_SET_ROUTE): the data source chosen while the codec's
 * I/O runs, the speaker again when it stops. (The codec's I/O is one for its input and output: the microphone's start counts, as
 * the route then matters to nothing -- the output is silence whatever it is.) The kernel logs the changes; this says why, and
 * what the kernel answered. Not the I/O thread's: StartIO, StopIO and property sets.
 */
static pthread_mutex_t route_lock = PTHREAD_MUTEX_INITIALIZER;
static int route_sent = -1;

static void
route_to_kernel(uint32_t route, const char *why)
{
	if (!routes_on()) {
		return;
	}
	pthread_mutex_lock(&route_lock);
	if ((int)route != route_sent) {
		if (sink < 0 || ioctl(sink, HAKIOS_AUDIO_SET_ROUTE, &route) < 0) {
			say("hakios: audio: route %s (%s): the kernel refused it (%s)\n", route == HAKIOS_AUDIO_ROUTE_SPEAKER ? "speaker" :
			    route == HAKIOS_AUDIO_ROUTE_RECEIVER ? "receiver" : "headphones", why, sink < 0 ? "no /dev/hakios-audio" : strerror(errno));
		} else {
			route_sent = (int)route;
			say("hakios: audio: route %s (%s)\n", route == HAKIOS_AUDIO_ROUTE_SPEAKER ? "speaker" :
			    route == HAKIOS_AUDIO_ROUTE_RECEIVER ? "receiver" : "headphones", why);
		}
	}
	pthread_mutex_unlock(&route_lock);
}

static uint32_t
route_selected(void)
{
	pthread_mutex_lock(&lock);
	uint32_t route = out_selected == OUT_HEADPHONES ? HAKIOS_AUDIO_ROUTE_HEADPHONES : HAKIOS_AUDIO_ROUTE_RECEIVER;

	pthread_mutex_unlock(&lock);
	return route;
}

/* VirtualAudio has set the output data source (with no lock held): the kernel is told if the codec runs, else at its start */
static void
route_data_source_changed(void)
{
	bool running;
	uint32_t route;

	/* (io_lock: one at a time with StartIO and StopIO, so that a stop's "speaker" is never followed by this one's route) */
	pthread_mutex_lock(&io_lock);
	route = route_selected();
	pthread_mutex_lock(&lock);
	running = false;
	for (unsigned i = 0; i < DEVICES; i++) {
		running = running || (devices[i].object == OBJECT_CODEC && devices[i].running != 0);
	}
	pthread_mutex_unlock(&lock);
	say("hakios: audio: data source set to '%s' (%s)\n", route == HAKIOS_AUDIO_ROUTE_HEADPHONES ? "hdpn" : "rcvr",
	    running ? "the codec runs: told to the kernel" : "the codec is idle: told to the kernel when it starts");
	if (running) {
		route_to_kernel(route, "data source set");
	}
	pthread_mutex_unlock(&io_lock);
}

static UInt64 codec_out_frames;         /* the codec output's frames consumed as silence (relaxed atomics) */

static OSStatus
start_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client)
{
	struct device *d = device_of(object);
	bool first;

	__atomic_fetch_add(&call_start, 1, __ATOMIC_RELAXED);
	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&io_lock);
	pthread_mutex_lock(&lock);
	first = d->running++ == 0;
	if (first) {
		__atomic_store_n(&d->anchor, mach_absolute_time(), __ATOMIC_RELEASE);
		d->cycles_at_start = __atomic_load_n(&d->cycles, __ATOMIC_RELAXED);
		if (d->object == OBJECT_SPEAKER) {
			written = refused = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	if (first) {
		io_told(d, true, client);
		/* (the speaker's: the actuator has an output too, and starting it is no reason to count the speaker's afresh) */
		if (d->object == OBJECT_SPEAKER) {
			say("hakios: audio: playing\n");
		}
		if (d->object == OBJECT_ACTUATOR) {
			haptic_open();
		}
		if (d->object == OBJECT_CODEC) {
			codec_open();
			if (routes_on()) {
				__atomic_store_n(&codec_out_frames, 0, __ATOMIC_RELAXED);
				route_to_kernel(route_selected(), "codec I/O starts");
			}
		}
	}
	pthread_mutex_unlock(&io_lock);
	return 0;
}

static OSStatus
stop_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client)
{
	struct device *d = device_of(object);
	bool last;

	__atomic_fetch_add(&call_stop, 1, __ATOMIC_RELAXED);
	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&io_lock);
	pthread_mutex_lock(&lock);
	last = d->running != 0 && --d->running == 0;
	pthread_mutex_unlock(&lock);
	if (last) {
		io_told(d, false, client);
		if (d->object == OBJECT_CODEC) {
			codec_close();
			if (routes_on()) {
				UInt64 frames = __atomic_load_n(&codec_out_frames, __ATOMIC_RELAXED);

				say("hakios: audio: the codec output consumed %llu.%02llu s as silence\n", frames / HAKIOS_AUDIO_RATE,
				    frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE);
				route_to_kernel(HAKIOS_AUDIO_ROUTE_SPEAKER, "codec I/O stops");
			}
		} else if (d->object == OBJECT_ACTUATOR) {
			haptic_stopped();
		} else if (d->output != 0) {
			say("hakios: audio: stopped after %llu.%02llu s (%llu frames not taken by %s)\n", written / HAKIOS_AUDIO_RATE,
			    written % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, refused, HAKIOS_AUDIO_DEVICE);
		}
	}
	pthread_mutex_unlock(&io_lock);
	return 0;
}

/*
 * Where the device's clock was last at a multiple of TIMESTAMP_PERIOD frames, and when. The I/O thread asks
 * every cycle, at real-time priority, and takes no lock here: the one it took was held elsewhere across an
 * ioctl, an open, a close and lines to the log, any of which could keep it waiting past its cycle. The whole
 * periods since the anchor are worked out from the anchor alone each time, as the count kept did.
 */
static OSStatus
get_zero_time_stamp(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client,
    Float64 *sample_time, UInt64 *host_time, UInt64 *seed)
{
	Float64 ticks_per_period = ticks_per_frame * TIMESTAMP_PERIOD;
	UInt64 now = mach_absolute_time(), anchor, periods;
	struct device *d = device_of(object);

	__atomic_fetch_add(&call_zts, 1, __ATOMIC_RELAXED);
	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	anchor = __atomic_load_n(&d->anchor, __ATOMIC_ACQUIRE);
	periods = now > anchor ? (UInt64)((Float64)(now - anchor) / ticks_per_period) : 0;
	/* (the last period that began at or before now, its start rounded as the host time given is) */
	while (periods > 0 && now < anchor + (UInt64)((Float64)periods * ticks_per_period)) {
		periods--;
	}
	while (now >= anchor + (UInt64)((Float64)(periods + 1) * ticks_per_period)) {
		periods++;
	}
	*sample_time = (Float64)periods * TIMESTAMP_PERIOD;
	*host_time = anchor + (UInt64)((Float64)periods * ticks_per_period);
	*seed = 1;
	return 0;
}

static OSStatus
will_do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    UInt32 operation, Boolean *will_do, Boolean *in_place)
{
	__atomic_fetch_add(&call_will_do, 1, __ATOMIC_RELAXED);
	*will_do = operation == kAudioServerPlugInIOOperationReadInput || operation == kAudioServerPlugInIOOperationWriteMix;
	*in_place = true;
	return 0;
}

static OSStatus
begin_end_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    __unused UInt32 operation, __unused UInt32 frames, __unused const AudioServerPlugInIOCycleInfo *cycle)
{
	return 0;
}

/*
 * What Darwin plays on the actuator -- the haptics: the system's feedbacks and the ringer's vibration,
 * CoreHaptics' patterns, UIKit's feedbacks, as waveforms of one channel -- goes to the kernel's motor
 * driver (/dev/hakios-haptic, bsd/dev/board/haptic.c, haptic=5), which plays Android's own
 * waveforms on the phone's motor by it. (Darwin plays on this device at all only because the device
 * tree says the phone's haptics are "closed-loop": see mkidentity.py.) Said the first time, and when
 * the actuator stops how often and how loud.
 */
static int haptic = -1;          /* the motor driver; -2: not there (the kernel runs without haptic=5) */
static unsigned haptic_played;   /* I/O cycles with something to feel in them, since the actuator started */
static int haptic_peak;
static uint64_t haptic_started;  /* mach time: when the actuator's I/O started, and when the last sound was heard */
static uint64_t haptic_heard;

static uint64_t
mach_us(uint64_t t)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return t * tb.numer / tb.denom / 1000;
}

/* (when the actuator starts, not on the I/O thread: an open() there could keep it past its deadline) */
static void
haptic_open(void)
{
	if (__atomic_load_n(&haptic, __ATOMIC_ACQUIRE) == -1) {
		int fd = open("/dev/hakios-haptic", O_WRONLY | O_NONBLOCK);

		__atomic_store_n(&haptic, fd >= 0 ? fd : -2, __ATOMIC_RELEASE);
	}
	haptic_played = 0;
	haptic_peak = 0;
	haptic_started = mach_absolute_time();
	if (trace_on()) {
		say("hakios: audio: trace: actuator I/O started at %llu us\n", mach_us(haptic_started));
	}
}

static void
haptic_stopped(void)
{
	say("hakios: audio: the actuator stops: %u cycles played, peak %d of 32768%s\n", haptic_played, haptic_peak,
	    __atomic_load_n(&haptic, __ATOMIC_ACQUIRE) >= 0 ? "" : " (no /dev/hakios-haptic: not felt)");
}

static void
actuator_write(const int16_t *samples, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle)
{
	static bool said;
	int peak = 0, fd = __atomic_load_n(&haptic, __ATOMIC_ACQUIRE);

	for (UInt32 i = 0; i < frames; i++) {
		int v = samples[i] < 0 ? -samples[i] : samples[i];

		peak = v > peak ? v : peak;
	}
	/* (silence is not written: the driver takes a gap of 30 ms for it, and a write per cycle is a call for nothing) */
	if (fd >= 0 && peak > 0) {
		(void)write(fd, samples, (size_t)frames * 2);
	}
	if (haptic_trace > 0 && peak > 256) {
		uint64_t now = mach_absolute_time();

		/* (the first sound after 30 ms of none: when it came, how long after the I/O began, how far ahead of its output time the cycle ran) */
		if (haptic_heard == 0 || mach_us(now - haptic_heard) > 30000) {
			int64_t ahead = (int64_t)cycle->mOutputTime.mHostTime - (int64_t)now;

			say("hakios: audio: trace: sound at %llu us, %llu us after the I/O began, cycle of %u frames, its output time %lld us ahead of "
			    "the write (write %s)\n", mach_us(now), mach_us(now - haptic_started), (unsigned)frames,
			    (long long)(ahead < 0 ? -(int64_t)mach_us((uint64_t)-ahead) : (int64_t)mach_us((uint64_t)ahead)), fd >= 0 ? "made" : "not made");
		}
		haptic_heard = now;
	}
	if (peak > 0) {
		haptic_played++;
		haptic_peak = peak > haptic_peak ? peak : haptic_peak;
	}
	/* (said once, the first time: the rest when the actuator stops, off this thread) */
	if (peak > 0 && !said) {
		said = true;
		say("hakios: audio: the actuator plays: %u frames, peak %d of 32768%s\n", (unsigned)frames, peak,
		    fd >= 0 ? "" : " (no /dev/hakios-haptic: not felt)");
	}
}

/*
 * A cycle of a device's I/O, counted once however many of its streams the cycle has (the speaker's output and input are
 * two calls of one cycle): by the HAL's own counter of the cycle where it gives one. Only this device's real-time thread
 * writes these; the report reads them.
 */
static void
count_cycle(struct device *d, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle)
{
	UInt64 counter = cycle != NULL ? cycle->mIOCycleCounter + 1 : 0;

	if (counter == 0 || counter != d->last_cycle) {
		d->last_cycle = counter;
		__atomic_store_n(&d->cycles, __atomic_load_n(&d->cycles, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
		__atomic_store_n(&d->frames, frames, __ATOMIC_RELAXED);
	}
}

static OSStatus
do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, AudioObjectID stream,
    __unused UInt32 client, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *buffer,
    __unused void *secondary)
{
	struct device *d = device_of(stream);
	UInt64 began = mach_absolute_time();

	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	count_cycle(d, frames, cycle);
	if (operation == kAudioServerPlugInIOOperationReadInput && stream == OBJECT_CODEC_INPUT) {
		codec_read(buffer, frames);
	} else if (operation == kAudioServerPlugInIOOperationReadInput) {
		/* the speaker's and Hawking's inputs: silence */
		memset(buffer, 0, (size_t)frames * 2 * d->input_channels);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_CODEC_OUTPUT) {
		/* the codec's output (audio_routes=1): consumed as silence; nothing of it goes to the kernel's sink */
		(void)__atomic_fetch_add(&codec_out_frames, frames, __ATOMIC_RELAXED);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_ACTUATOR_OUTPUT) {
		actuator_write(buffer, frames, cycle);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == d->output) {
		/* the kernel takes it all or leaves it: this thread must not wait */
		if (sink < 0 || write(sink, buffer, (size_t)frames * HAKIOS_AUDIO_FRAME) < 0) {
			refused += frames;
		}
		written += frames;
	}
	(void)__atomic_fetch_add(&own_ticks, mach_absolute_time() - began, __ATOMIC_RELAXED);
	return 0;
}

static AudioServerPlugInDriverInterface interface = {
	NULL, query_interface, add_ref, release, initialize, create_device, destroy_device, add_device_client,
	remove_device_client,
	configuration_change, configuration_change, has_property, is_property_settable, get_property_data_size,
	get_property_data, set_property_data, start_io, stop_io, get_zero_time_stamp, will_do_io_operation,
	begin_end_io_operation, do_io_operation, begin_end_io_operation,
};
static AudioServerPlugInDriverInterface *driver = &interface;

/* The factory named in the bundle's Info.plist. */
void *
HakiosAudio_Create(__unused CFAllocatorRef allocator, CFUUIDRef type)
{
	return CFEqual(type, kAudioServerPlugInTypeUUID) ? &driver : NULL;
}
