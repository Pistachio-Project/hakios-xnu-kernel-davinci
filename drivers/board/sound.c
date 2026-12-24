/*
 * The sound, step 3: what the audio DSP's services are told so that the speakers play. Which TDM
 * interface and pins the amplifiers are on is the board's speaker { }; nothing here happens
 * unless boot-arg sound=N asks for it, with adsp=1 (board/adsp.c), which starts the DSP and
 * calls hakios_sound_dsp_up() once its audio services are up.
 *
 * Under Android the speakers' sound goes from the audio server through three of the DSP's
 * services: ASM, a stream the samples are written into; ADM, the matrix that routes a stream to
 * a device path ("COPP"); and AFE, the port at the SoC's interface. The amplifiers
 * (board/speaker.c) sit on one of the SoC's TDM interfaces, which the DSP runs; the board's
 * speaker { } tdm says which (the primary is Android's PRI_TDM_RX_0, AFE port 0x9000 in group
 * 0x9100). The samples themselves lie in memory of ours that the DSP reads through the
 * application processors' SMMU, as the SoC file's smmu { } audio-stream (Android:
 * qcom,msm-audio-ion, e.g. iommus <&apps_smmu 0x1801 0>, its addresses from
 * 0x10000000, and the stream's low four bits in bits 32 to 35 of every address the DSP is given:
 * qcom,smmu-sid-mask 0xf, msm_audio_ion.c).
 *
 *   sound=1  the port: the TDM pins to the interface, the interface's bit clock, the group, the
 *            port, started; whether the bit clock and the frame sync then toggle at the pins is
 *            looked at; held for sound_secs (default 3), then everything stopped and put back
 *   sound=2  ... and a stream: our memory shown to the DSP through the SMMU, a device path
 *            (ADM) to the port, an ASM stream routed to it, and a test tone -- 1 kHz at -20 dBFS,
 *            both channels -- written into it for sound_secs (at most 3); the DSP's "written"
 *            events say whether it takes the samples at 48 kHz. The amplifiers stay off.
 *   sound=3  ... and the amplifiers, with the tone playing: set up as Android's driver sets them
 *            up, started once the clock runs, faded in to sound_below eighths of a dB under
 *            Android's own level (default 240: 30 dB under; the Mi 9T 144; the least it may be is 0, the most 960), faded
 *            out and powered down at the end. Audible.
 *   sound=4  (the davinci's default; sound=0 turns it off) what Darwin plays (/dev/hakios-audio, board/audio.c), until the run ends: the port
 *            and the stream as above, kept running (silence when Darwin writes nothing); the
 *            amplifiers set up once and powered down, started and faded in (the driver's quick
 *            fade) whenever a write is not silence, stopped after three seconds of silence; their
 *            level is what is set on the plug-in's volume control (ioctl HAKIOS_AUDIO_SET_VOLUME):
 *            so far under sound_below, which stays the loudest, and at 0 they stay off. (Darwin sets
 *            that control only once, to the top, and applies its volume to the samples itself --
 *            see components/audio/audio_plugin.c --; at its volume 0 it writes silence, and the
 *            amplifiers stay off for that too.) On their way the samples go through the speakers'
 *            guard (board/guard.c), in place of the DSP's speaker protection that Android has:
 *            sound_gain eighths of a dB of gain (most, and the default, 96, 12 dB; 48 on the Mi 9T: Darwin's own processing
 *            keeps its top that far under full scale), a high-pass filter, three averages of the
 *            power at the speakers and a peak limiter. sound_guard_as=N, for a test: the guard
 *            reckons the amplifiers N eighths of a dB under Android's level (louder than they are)
 *            and holds back as it would there -- with sound_below=720 (the amplifiers at -90 dB)
 *            what it does at the loudest can be seen in the log and the recording without a sound.
 *            Amplifiers given up on (one would not start, or reported a fault, or did not answer)
 *            may not have been seen to power down (board/speaker.c tries again, every 200 ms): from
 *            then on until the run ends the DSP is sent silence in place of what Darwin plays.
 *
 * The numbers are Android's own, from the phone's live device tree (qcom,msm-dai-tdm-pri-rx and
 * its port, the pins pri_tdm_*_active), its mixer paths (the speaker: PRI_TDM_RX_0 at 48 kHz,
 * two channels, S32_LE) and its vendor's open kernel (techpack/audio: asoc/lahaina.c,
 * asoc/msm-dai-q6-v2.c, dsp/q6afe.c, dsp/q6adm.c, dsp/q6asm.c):
 *   - the bit clock: the interface's internal one (clock 0x200, "PRI_TDM_IBIT"), attribute 4
 *     ("invert, couple no", msm-dai-q6-v2.c's default; the tree names none), at 48000 x 32 bits x
 *     2 slots = 3.072 MHz -- the machine driver sets that rate itself (lahaina.c, which on the phone this was
 *     found on halves its four slots to two: "Using default tdm max slot: 4" in Android's log), not the
 *     tree's 1.536 MHz
 *   - the group: ports 0x9000 and 0x9002, two 32-bit slots, mask 3, 48 kHz
 *   - the port: two channels of 32 bits at 48 kHz, linear PCM; sync mode 0, sync source 1, data
 *     out 0, inverted sync 1, data delay 1; slot mapping: channels at byte offsets 0 and 4 (slot
 *     0, the amplifier at 0x35; slot 1, the one at 0x34), MSB-aligned
 *   - the pins: GPIO 97 (bit clock) and 100 (frame sync) function mi2s0, 8 mA, no pull, output
 *     high; 98 and 99 (data in and out) function mi2s0, 8 mA, no pull (pinctrl-yupik.c: function
 *     1 for all four)
 *   - the path: ADM's device open (version 5) for playback to port 0x9000 with no processing
 *     (topology 0x10312), two channels, 24 bits, 48 kHz; the stream: ASM session 1, stream 1,
 *     opened for writing linear PCM of 16 bits, no processing (0x10c68), routed to that path
 *
 * What is started is stopped, and what is written is put back, when the time is over -- or, if
 * the DSP is to be shut down earlier (the run's end), before that (hakios_sound_dsp_down()).
 * The amplifiers are powered down on a panic's way out (hakios_sound_quiesce()).
 *
 * Message layouts: the files above, and Linux's sound/soc/qcom/qdsp6/ (q6afe.c, q6adm.c,
 * q6asm.c); the SMMU: board/wifi.c, which does the same for the Wi-Fi's stream.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/board/audio.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "smmu.h"
#include "cache.h"
#include "board.h"
#include "log.h"
#include "time.h"

/* The SMMU's match registers and contexts are found free and taken by the Wi-Fi's start as well (board/wifi.c). */
extern lck_mtx_t hakios_smmu_lock;

static LCK_GRP_DECLARE(sound_lock_group, "hakios-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lock_group);  /* the path being set up or taken down */

static uint32_t level, seconds = 3, below = 240, pause_ms = 1000, gain = HAKIOS_GUARD_MAX_GAIN;
static uint32_t guard_as = UINT32_MAX;  /* boot-arg sound_guard_as=N: the guard reckons the amplifiers at most N under (a test) */
static char last_write[96] = "nothing written";

/* ---- what is said: to the loader's log as well, as it happens ---------------------------------------- */

HAKIOS_DEFINE_SAY(true)

/* The time of day (UTC, as the host gave it: boot-arg epoch) and since the kernel began, for whoever listens. */
static void
say_when(const char *what)
{
	clock_sec_t secs;
	clock_usec_t usecs;
	uint64_t up = now_us();

	clock_get_calendar_microtime(&secs, &usecs);
	say("sound: %s at %02lu:%02lu:%02lu.%01u UTC (%llu.%01llu s after the kernel began)\n", what, (unsigned long)(secs / 3600 % 24),
	    (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60), (unsigned)(usecs / 100000), up / 1000000, up / 100000 % 10);
}

static volatile bool reopening;         /* the idle path is being opened again (boot-arg audio_idle_close): no loader pauses */

/* Time for the loader to note what has just been said, before something not yet seen to be harmless. */
static void
announce(const char *what)
{
	say("sound: %s\n", what);
	if (pause_ms && !reopening) {
		sleep_ms(pause_ms);
	}
}

#define HAKIOS_MMIO_EXACT
#include "mmio.h"

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	value = rd(b->base + offset);
	say("sound: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	say("sound: about to write %s %s at %#x: %#x\n", b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "wrote %#x to %s %s at %#x", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the TDM pins ------------------------------------------------------------------------------------- */

static struct block tlmm = { "pin controller", 0, 0x100000 };   /* where: the SoC file's pins { }, at the start */
#define GPIO_CFG(n)             hakios_tlmm_offset(hakios_board(), (n))         /* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output */
#define GPIO_IO(n)              (hakios_tlmm_offset(hakios_board(), (n)) + 4)     /* bit 0 in, bit 1 out */
#define CFG_8MA                 (3u << 6)
#define CFG_OUTPUT              (1u << 9)

/*
 * The sound's four pins. Which pins of the SoC they are, and which of a pin's functions is the sound's,
 * is the board file's speaker { } (sound_pins in this order, sound_function); what each is set to is
 * Android's active state for them.
 */
#define TDM_PINS                4
/*
 * The Mi 9T's (SM7150, the feature "adsp-sm7150", the amplifier a TFA9874 on board/tfa9874.h) is wired to the SoC's primary
 * MI2S, not a TDM interface, and its board.dts has no speaker { }: its numbers are here (the phone's live device tree and
 * pinctrl-sdmmagpie.c: gpio49 bit clock, gpio50 frame sync, gpio51 data 0 = out, gpio52 data 1 = in; all four function 1,
 * "pri_mi2s" / "pri_mi2s_ws"; AFE port 0x1000, its bit clock Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT 0x100).
 */
static bool mi2s;
static uint32_t mi2s_clock_attribute = 1;       /* MI2S_CLOCK_ATTRIBUTE, below */
static const uint8_t mi2s_pins[TDM_PINS] = { 49, 50, 52, 51 };
#define SOUND_PIN(i)            (mi2s ? mi2s_pins[i] : hakios_board()->speaker.sound_pin[i])
#define SOUND_FUNCTION          (mi2s ? 1u : (uint32_t)hakios_board()->speaker.sound_function)
static struct {
	unsigned pin;
	char name[32];                  /* "gpioN (bit clock)" */
	const char *what;
	uint32_t cfg, io;               /* without the function, which is the board's */
} tdm_pins[TDM_PINS] = {
	{ .what = "bit clock", .cfg = CFG_8MA | CFG_OUTPUT, .io = 2 },
	{ .what = "frame sync", .cfg = CFG_8MA | CFG_OUTPUT, .io = 2 },
	{ .what = "data in", .cfg = CFG_8MA, .io = 0 },
	{ .what = "data out", .cfg = CFG_8MA, .io = 0 },
};
static uint32_t found_cfg[TDM_PINS], found_io[TDM_PINS];
static bool pins_taken;

static void
pins_on(void)
{
	for (unsigned i = 0; i < TDM_PINS; i++) {
		tdm_pins[i].pin = SOUND_PIN(i);
		snprintf(tdm_pins[i].name, sizeof(tdm_pins[i].name), "gpio%u (%s)", tdm_pins[i].pin, tdm_pins[i].what);
	}
	for (unsigned i = 0; i < TDM_PINS; i++) {
		found_cfg[i] = get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
		found_io[i] = get(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin));
	}
	pins_taken = true;
	for (unsigned i = 0; i < TDM_PINS; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), tdm_pins[i].io);
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), tdm_pins[i].cfg | SOUND_FUNCTION << 2);
	}
}

static void
pins_off(void)
{
	if (!pins_taken) {
		return;
	}
	for (unsigned i = 0; i < TDM_PINS; i++) {
		put(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin), found_cfg[i]);
		put(&tlmm, tdm_pins[i].name, GPIO_IO(tdm_pins[i].pin), found_io[i] & 2);
		get(&tlmm, tdm_pins[i].name, GPIO_CFG(tdm_pins[i].pin));
	}
	pins_taken = false;
}

/* Whether a pin toggles: read many times as fast as it goes. */
static void
pin_activity(unsigned pin, const char *name, uint32_t *changes, uint32_t *ones)
{
	uint32_t last = rd(tlmm.base + GPIO_IO(pin)) & 1, reads = 20000;
	uint64_t began = now_us();

	*changes = *ones = 0;
	for (uint32_t i = 0; i < reads; i++) {
		uint32_t now = rd(tlmm.base + GPIO_IO(pin)) & 1;

		*changes += now != last;
		*ones += now;
		last = now;
	}
	say("sound: %s: %u changes and %u ones in %u reads (%llu us)\n", name, *changes, *ones, reads, now_us() - began);
}

/* Whether the interface's bit clock and frame sync run, seen at the board's pins for them. */
static bool
tdm_clock_runs(void)
{
	uint32_t changes, ones, sync_changes, sync_ones;

	pin_activity(tdm_pins[0].pin, tdm_pins[0].name, &changes, &ones);
	pin_activity(tdm_pins[1].pin, tdm_pins[1].name, &sync_changes, &sync_ones);
	return changes > 100 && sync_changes > 4;
}

/* ---- APR ------------------------------------------------------------------------------------------- */

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u
#define APR_WAIT_MS             1000

static volatile bool command_quiet;     /* the protection's looks, 20 a second: only what goes wrong is said */

/*
 * One command, its answer waited for: true if the answer is the basic one with status 0, or the
 * opcode `wanted' (then in *answer).
 */
static bool
command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	snprintf(last_write, sizeof(last_write), "sent %s (opcode %#x)", what, opcode);
	if (!hakios_adsp_apr(service, port, 0, opcode, payload, length, APR_WAIT_MS, answer)) {
		say("sound: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", what, opcode, service, port);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		if (answer->words[1] == 0 && command_quiet) {
			return wanted == 0;
		}
		say("sound: %s: %s%s\n", what, answer->words[1] == 0 ? "done" : "REFUSED: ", answer->words[1] == 0 ? "" :
		    hakios_apr_status_name(answer->words[1]));
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("sound: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

/* ---- AFE: the port ---------------------------------------------------------------------------------- */

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_I2S_CONFIG                 0x0001020du
#define AFE_PARAM_ID_TDM_CONFIG                 0x0001029du
#define AFE_MODULE_TDM                          0x0001028au
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG   0x00010297u
#define AFE_MODULE_GROUP_DEVICE                 0x00010254u
#define AFE_PARAM_ID_GROUP_DEVICE_ENABLE        0x00010256u
#define AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG    0x0001029eu
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u

/*
 * Which of the SoC's TDM interfaces the amplifiers are on is the board's speaker { } tdm: 0 the primary,
 * 1 the secondary, 2 the tertiary, 3 the quaternary, 4 the quinary. The DSP numbers each interface's ports, its
 * group and its internal bit clock alike (Linux: sound/soc/qcom/qdsp6/q6afe.c, q6afe.h; the group as the
 * vendor's kernel has it, the port's number + 0x100).
 */
#define TDM                     ((uint32_t)hakios_board()->speaker.tdm)
#define MI2S_PORT               0x1000u         /* AFE_PORT_ID_PRIMARY_MI2S_RX */
#define MI2S_CLOCK_IBIT         0x100u          /* Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT */
/*
 * The amplifier's I2S on the wire: 24-bit samples in 32-bit slots, 2 channels, 48 kHz, so a bit clock of 48000 x 2 x 32 =
 * 3.072 MHz -- what Android has on this phone's primary MI2S, found from the amplifier's registers and from its vendor's
 * driver (techpack/audio/asoc/codecs/tfa98xx/src/tfa_dsp.c, tfa_dev_start): for an ALSA stream of 24 or 32 bits it writes
 * TDMNBCK=2 (64 clocks to the frame), TDMSLLN=31 (32-bit slots) and TDMSSIZE=31 (32-bit samples), for 16 bits 0, 15 and 15;
 * Android's trace read exactly the first three (registers 0x20 = 0x2890, 0x21 = 0xc1f1, 0x22 = 0x047c), so its machine
 * driver (sm6150.c, mixer path format S24_LE) ran the port with bit_width 24 and the bit clock at rate x 2 x 32
 * (get_mi2s_bits_per_sample() is 32 for every format but S16_LE). AFE_PARAM_ID_I2S_CONFIG's bit_width is the slot's
 * sample width (16 or 24: msm-dai-q6-v2.c sets nothing else), the clock is set apart by AFE_PARAM_ID_CLOCK_SET, and the
 * amplifier's own set-up (fw/tfa9874.seq [setup]) expects this wire. The ASM stream stays 16-bit; the DSP's matrix widens
 * it, and the samples are still turned down to at most -50 dBFS first.
 */
#define MI2S_BITS               24              /* AFE_PARAM_ID_I2S_CONFIG bit_width */
#define MI2S_SLOT_BITS          32              /* bits a channel takes on the wire: the bit clock is RATE x 2 x this = 3.072 MHz */
#define MI2S_CLOCK_ATTRIBUTE    1               /* ..._COUPLE_NO; sound_clk_attr=N: another attribute of the MI2S bit clock, for a try */
#define PORT                    (mi2s ? MI2S_PORT : 0x9000u + 0x10u * TDM)         /* *_TDM_RX_0 */
#define GROUP                   (PORT + 0x100u)                 /* *_TDM_RX */
#define GROUP_OTHER_PORT        (PORT + 2u)                     /* *_TDM_RX_1 */
#define PORT_INVALID            0xffff
#define CLOCK_TDM_IBIT          (0x200u + 2u * TDM)             /* Q6AFE_LPASS_CLK_ID_*_TDM_IBIT */
#define CLOCK_INVERT_COUPLE_NO  4
#define RATE                    48000
#define SLOTS                   2
#define SLOT_BITS               32
#define PORT_BITS               32              /* the mixer path's S32_LE */

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

struct afe_group_tdm {
	uint32_t version;
	uint16_t group, reserved;
	uint16_t ports[8];
	uint32_t channels, rate, bits;
	uint16_t slots, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

/*
 * AFE_PARAM_ID_I2S_CONFIG v1, in the order of the phone's own kernel (techpack/audio/include/dsp/apr_audio-v2.h,
 * struct afe_param_id_i2s_cfg): version, the four 16-bit fields, THEN the rate, then format and a spare. The rate second,
 * as this had it, put 48000's low half (0xbb80) where the DSP reads the bit width: "REFUSED: bad parameter"
 * (logs/165926-run.log, the first davinci tone run, the amplifier never touched).
 */
struct afe_i2s_cfg {
	uint32_t version;
	uint16_t bits, channel_mode, mono_stereo, ws_source;
	uint32_t rate;
	uint16_t data_format, reserved;
} __attribute__((packed));
_Static_assert(sizeof(struct afe_i2s_cfg) == 20, "afe_param_id_i2s_cfg is 20 bytes");
/*
 * The MI2S wire and the amplifier's own set-up must agree, or the amplifier takes its samples from the wrong bits: fw/tfa9874.seq
 * [setup] writes TDMNBCK=2 (64 bit clocks to the frame), TDMSLLN=31 and TDMSSIZE=31 (32-bit slots), and [check] refuses any
 * other value in 0x20..0x22. So this side is pinned to 2 slots of 32 clocks at 48 kHz (3.072 MHz) with the sample (24 bits)
 * that fills it as Android's did (24 bits: Qualcomm's machine driver pairs a 3.072 MHz clock only with 24 or 32-bit formats,
 * and with 16 bits the DSP would frame the port at 32 clocks, half what the amplifier counts): a change here without the
 * script's three lines (and [check]'s) does not compile.
 */
_Static_assert(MI2S_SLOT_BITS == 32 && RATE * MI2S_SLOT_BITS * 2 == 3072000, "the MI2S wire is what fw/tfa9874.seq [setup] sets the amplifier to");
_Static_assert(MI2S_BITS == 24, "24-bit samples in the 32-bit slots, as Android's port and fw/tfa9874.seq [setup]");

struct afe_group_enable {
	uint16_t group, enable;
} __attribute__((packed));

struct afe_tdm {
	uint32_t version, channels, rate, bits;
	uint16_t data_format, sync_mode, sync_source, slots, data_out, invert_sync, data_delay, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_slot_mapping {
	uint32_t version;
	uint16_t channels, bits;
	uint32_t align;
	uint16_t offsets[8];
} __attribute__((packed));

/* A parameter for the AFE as a whole (its clocks, its groups): in the packet, not in shared memory. */
static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*p) + size;          /* payload size; address 0 and handle 0: in band */
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

/* A parameter of a port. */
static bool
afe_port_param(const char *what, uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool clock_on, group_on, port_on;
static bool tfadsp_on(void);    /* (the speaker protection: included below) */
static void tfadsp_off(void);

static bool
afe_clock(bool on)
{
	struct afe_clock_set clock = { 1, CLOCK_TDM_IBIT, RATE * SLOT_BITS * SLOTS, CLOCK_INVERT_COUPLE_NO, 0, on };

	if (mi2s) {
		clock.id = MI2S_CLOCK_IBIT;
		clock.hz = RATE * MI2S_SLOT_BITS * 2;
		clock.attribute = (uint16_t)mi2s_clock_attribute;
		return afe_service_param(on ? "the MI2S bit clock at 3.072 MHz, on" : "the MI2S bit clock, off", AFE_MODULE_CLOCK_SET,
		           AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
	}
	return afe_service_param(on ? "the TDM bit clock at 3.072 MHz, on" : "the TDM bit clock, off", AFE_MODULE_CLOCK_SET,
	           AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

static bool
afe_on(void)
{
	struct afe_group_tdm group = {
		.version = 1, .group = GROUP, .ports = { PORT, GROUP_OTHER_PORT, PORT_INVALID, PORT_INVALID, PORT_INVALID,
		                                         PORT_INVALID, PORT_INVALID, PORT_INVALID },
		.channels = SLOTS, .rate = RATE, .bits = SLOT_BITS, .slots = SLOTS, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_group_enable enable = { GROUP, 1 };
	struct afe_tdm tdm = {
		.version = 1, .channels = 2, .rate = RATE, .bits = PORT_BITS, .data_format = 0, .sync_mode = 0, .sync_source = 1,
		.slots = SLOTS, .data_out = 0, .invert_sync = 1, .data_delay = 1, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_slot_mapping mapping = { .version = 1, .channels = 2, .bits = PORT_BITS, .align = 0,
		                            .offsets = { 0, 4, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	uint16_t start[2] = { PORT, 0 };

	if (mi2s) {
		struct afe_i2s_cfg i2s = { .version = 1, .rate = RATE, .bits = MI2S_BITS, .channel_mode = 1 /* SD0 */,
			                   .mono_stereo = 1 /* stereo */, .ws_source = 1 /* ours: the SoC is the master */,
			                   .data_format = 0 /* linear PCM */ };

		say("sound: the amplifier's MI2S interface: the primary, port %#x, its bit clock %#x, data line 0, 48 kHz, 24 bits in 32-bit slots\n",
		    PORT, MI2S_CLOCK_IBIT);
		announce("the DSP is asked for the MI2S interface's bit clock, the port and its start (AFE)");
		clock_on = afe_clock(true);
		if (!clock_on) {
			return false;
		}
		(void)tfadsp_on();      /* (without it the sound goes on as it was: the level is no louder with it) */
		if (!afe_port_param("the port: 2 channels of 24 bits (32-bit slots) at 48 kHz, I2S master, data line 0", PORT,
		    AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s))) {
			return false;
		}
		port_on = command("the port, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
		return port_on;
	}
	say("sound: the amplifiers' TDM interface: %u (speaker { } tdm), its port %#x in group %#x (with %#x), its bit clock %#x\n", TDM,
	    PORT, GROUP, GROUP_OTHER_PORT, CLOCK_TDM_IBIT);
	announce("the DSP is asked for the TDM interface's bit clock, the group, the port and its start (AFE)");
	clock_on = afe_clock(true);
	if (!clock_on) {
		return false;
	}
	group_on = afe_service_param("the group: its two ports, 2 slots of 32 bits, 48 kHz", AFE_MODULE_GROUP_DEVICE,
	    AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG, &group, sizeof(group)) &&
	    afe_service_param("the group, on", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable,
	    sizeof(enable));
	if (!group_on) {
		return false;
	}
	if (!afe_port_param("the port: 2 channels of 32 bits at 48 kHz in 2 slots, sync 0 1, inverted, delay 1",
	    PORT, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_TDM_CONFIG, &tdm, sizeof(tdm)) ||
	    !afe_port_param("the port's slots: channels at bytes 0 and 4", PORT, AFE_MODULE_TDM, AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG,
	    &mapping, sizeof(mapping))) {
		return false;
	}
	port_on = command("the port, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return port_on;
}

static void
afe_off(void)
{
	uint16_t stop[2] = { PORT, 0 };
	struct afe_group_enable disable = { GROUP, 0 };

	if (port_on) {
		command("the port, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		port_on = false;
	}
	tfadsp_off();
	if (group_on) {
		afe_service_param("the group, off", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &disable,
		    sizeof(disable));
		group_on = false;
	}
	if (clock_on) {
		afe_clock(false);
		clock_on = false;
	}
}

/* ---- the DSP's view of our memory: stream 0x1801 of the SMMU ------------------------------------------- */

static struct block apps_smmu = { "apps smmu", 0, 0x2000 };     /* where: the SoC file's smmu { }, at the start */
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000 };              /* the second page: a word per context */
static struct block apps_smmu_context = { "apps smmu, the audio context", 0, 0x1000 };
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define AUDIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as board/wifi.c's */

#define AUDIO_STREAM            (hakios_board()->smmu.audio_stream[0])     /* the SoC file's smmu { } */
#define AUDIO_STREAM_MASK       (hakios_board()->smmu.audio_stream[1])
#define AUDIO_ADDRESSES         0x10000000ull   /* dt: qcom,iommu-dma-addr-pool of qcom,msm-audio-ion */
#define FASTRPC_STREAM          (((uint32_t)AUDIO_STREAM & ~0xfu) | FASTRPC_STREAM_NIBBLE)
#define AUDIO_STREAM_BITS       ((uint64_t)(AUDIO_STREAM & 0xf) << 32)    /* the stream's low bits, where the DSP takes them from */

#define PERIODS                 8
#define PERIOD_FRAMES           960             /* 20 ms */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
#define BUFFER_BYTES            (PERIODS * 4096)        /* a page each */
#define MIC_BYTES               (16 * 4096)             /* the microphones' (board/mic.c), behind the periods */
#define FASTRPC_BYTES           (16 * 4096)             /* the DSP's FastRPC messages' (board/adsp.c, adsp_fastrpc), behind the microphones' */
#define TFADSP_BYTES            4096                    /* the speaker protection's (tfadsp.h), behind the FastRPC's */
#define TFADSP_AT               (BUFFER_BYTES + MIC_BYTES + FASTRPC_BYTES)
#define SHARED_BYTES            (TFADSP_AT + TFADSP_BYTES)
#define FASTRPC_STREAM_NIBBLE   3               /* Android's adsprpc: compute context banks 0x1b23 to 0x1b28, the DSP taking the stream from the address */

static struct {
	bool found, on, passed;         /* passed: the boot chain lets the stream through untranslated */
	bool fastrpc_wanted, fastrpc_ok;        /* the FastRPC stream (hakios_audio_dsp_fastrpc_stream()) asked for, and not in somebody's way */
	/*
	 * fastrpc_on: a second match register of ours (fastrpc_match) sends the FastRPC stream through the audio context. Not a
	 * mask on the audio one: the SMMU here takes no match register with a mask (logs/195318-run.log: 0x80021b21 read back 0).
	 */
	bool fastrpc_on;
	uint32_t fastrpc_match, fastrpc_old_smr, fastrpc_old_s2cr;
	uint32_t page, pages, match, context, old_smr, old_s2cr, old_sctlr;
	vm_offset_t tables;             /* three of 4K: the root, one of the second level, one of the third */
} space;
static vm_offset_t buffer;              /* BUFFER_BYTES of ours, the periods (and MIC_BYTES behind them: the microphones') */
static uint64_t buffer_address;         /* as the DSP is to know it */

static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t scr0 = get(&apps_smmu, "scr0", SMMU_SCR0), idr0 = get(&apps_smmu, "idr0", SMMU_IDR0);
	uint32_t idr1 = get(&apps_smmu, "idr1", SMMU_IDR1), matches = idr0 & 0xff, contexts = idr1 & 0xff;

	if (scr0 & 1u << 3) {
		say("sound: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * space.pages * space.page != 0x100000) {
		say("sound: the SMMU says it has 2 x %u pages of %#x bytes, not a megabyte: its contexts are not looked for\n",
		    space.pages, space.page);
		return false;
	}
	space.match = ~0u;
	space.fastrpc_match = ~0u;
	space.fastrpc_ok = space.fastrpc_wanted;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (space.fastrpc_ok && ((stream ^ FASTRPC_STREAM) & ~mask) == 0 && ((stream ^ AUDIO_STREAM) & ~mask) != 0) {
				/* (two match registers for one stream is a conflict fault: the audio stream is left as it is, without the FastRPC's) */
				say("sound: match register %u covers the FastRPC stream %#x already (stream %#x mask %#x, s2cr %#x): it is somebody's, "
				    "and FastRPC gets no memory here\n", n, FASTRPC_STREAM, stream, mask, s2cr);
				space.fastrpc_ok = false;
			}
			if (((stream ^ AUDIO_STREAM) & ~mask) == 0) {
				say("sound: match register %u covers the audio stream already: stream %#x mask %#x, s2cr %#x\n", n,
				    stream, mask, s2cr);
				if ((s2cr >> 16 & 3) == 1) {
					space.passed = true;
					return true;
				}
				say("sound: ... and does not let it through untranslated: it is somebody's, and is left alone\n");
				return false;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		} else if (space.fastrpc_match == ~0u) {
			space.fastrpc_match = n;
			space.fastrpc_old_smr = smr;
			space.fastrpc_old_s2cr = s2cr;
		}
	}
	if (space.fastrpc_ok && space.fastrpc_match == ~0u) {
		say("sound: no second free match register for the FastRPC stream %#x: FastRPC gets no memory here\n", FASTRPC_STREAM);
		space.fastrpc_ok = false;
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		say("sound: the SMMU has no match register or no context left\n");
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + space.page;
	if (apps_smmu_context.phys != apps_smmu.phys + (space.pages + space.context) * space.page) {
		/*
		 * A context other than the one an earlier look found (that look came to nothing, or the one it found was
		 * given back and taken by somebody else since): mapped where it is. The mapping of the old one would have
		 * this one's registers written into that one -- which may be the Wi-Fi's or the modem's by now.
		 */
		apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
		apps_smmu_context.base = 0;
	}
	say("sound: the boot chain has set nothing up for stream %#x; free: match register %u (smr %#x, s2cr %#x) and context %u, at "
	    "%#x\n", AUDIO_STREAM, space.match, space.old_smr, space.old_s2cr, space.context, apps_smmu_context.phys);
	space.old_sctlr = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
	if (space.old_sctlr & 1) {
		say("sound: CONTEXT %u IS SWITCHED ON although no stream is sent through it: it is somebody's, and is left alone\n",
		    space.context);
		return false;
	}
	space.found = true;
	return true;
}

static void
space_faults(void)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = rd(apps_smmu_context.base + SMMU_CB_FSR);
	global = rd(apps_smmu.base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("sound: the SMMU has refused the DSP nothing (context %u: fsr %#x; sgfsr 0)\n", space.context, status);
		return;
	}
	say("sound: THE SMMU HAS REFUSED A REQUEST: context %u: status %#x, address %#llx, syndrome %#x; the SMMU as a whole: status "
	    "%#x, stream %#x\n", space.context, status, (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 |
	    rd(apps_smmu_context.base + SMMU_CB_FAR), rd(apps_smmu_context.base + SMMU_CB_FSYNR0), global,
	    rd(apps_smmu.base + SMMU_SGFSYNR1));
}

static void space_off(void);

/* Our buffer behind the DSP's addresses from AUDIO_ADDRESSES on, through a context of ours. */
static bool
space_on(void)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t smr = SMMU_SMR(space.match), s2cr = SMMU_S2CR(space.match), sees;

	sees = 1u << 31 | (uint32_t)AUDIO_STREAM_MASK << 16 | AUDIO_STREAM;

	/* (made once and kept: the next user after the last has left finds them as they were, the same buffer behind them) */
	if (space.tables == 0 &&
	    kmem_alloc(kernel_map, &space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		space.tables = 0;
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	third = (uint64_t *)(space.tables + 8192);
	root[AUDIO_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[AUDIO_ADDRESSES >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (unsigned page = 0; page < SHARED_BYTES / 4096; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + page] = kvtophys(buffer + 4096 * page) | AUDIO_PTE;
	}
	hakios_cache_flush(space.tables, space.tables + 3 * 4096);
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	say("sound: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx) for the %u KB of the periods and the microphones' "
	    "at %#llx, and match register %u sends stream %#x through it\n", space.context, table_root & PTE_ADDRESS,
	    SHARED_BYTES / 1024, AUDIO_ADDRESSES, space.match, AUDIO_STREAM);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	space.on = true;
	put(&apps_smmu, "s2cr", s2cr, space.context);
	put(&apps_smmu, "smr", smr, sees);
	if (get(&apps_smmu, "smr", smr) != sees || (get(&apps_smmu, "s2cr", s2cr) & 0x300ff) != space.context ||
	    !(get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR) & 1) ||
	    get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("sound: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u\n", AUDIO_STREAM,
		    space.context);
		space_off();            /* (nobody uses it now: what was written is put back, not left behind) */
		return false;
	}
	say("sound: THE AUDIO STREAM GOES THROUGH CONTEXT %u of the SMMU, with our page tables\n", space.context);
	if (space.fastrpc_ok) {
		uint32_t smr2 = SMMU_SMR(space.fastrpc_match), s2cr2 = SMMU_S2CR(space.fastrpc_match);
		uint32_t sees2 = 1u << 31 | FASTRPC_STREAM;

		/* (the same context, the same tables: only our own pages behind either stream) */
		put(&apps_smmu, "s2cr", s2cr2, space.context);
		put(&apps_smmu, "smr", smr2, sees2);
		if (get(&apps_smmu, "smr", smr2) == sees2 && (get(&apps_smmu, "s2cr", s2cr2) & 0x300ff) == space.context) {
			space.fastrpc_on = true;
			say("sound: THE FASTRPC STREAM %#x GOES THROUGH CONTEXT %u too (match register %u)\n", FASTRPC_STREAM, space.context,
			    space.fastrpc_match);
		} else {
			/* (put back; the audio goes on without it) */
			say("sound: THE SMMU DID NOT TAKE THE FASTRPC STREAM %#x (match register %u): FastRPC gets no memory, the audio goes on\n",
			    FASTRPC_STREAM, space.fastrpc_match);
			put(&apps_smmu, "smr", smr2, space.fastrpc_old_smr);
			put(&apps_smmu, "s2cr", s2cr2, space.fastrpc_old_s2cr);
			space.fastrpc_ok = false;
		}
	}
	return true;
}

static void
space_off(void)
{
	if (!space.on) {
		return;
	}
	space_faults();
	say("sound: the audio stream and context %u of the SMMU are put back as they were found\n", space.context);
	if (space.fastrpc_on) {
		put(&apps_smmu, "smr", SMMU_SMR(space.fastrpc_match), space.fastrpc_old_smr);
		put(&apps_smmu, "s2cr", SMMU_S2CR(space.fastrpc_match), space.fastrpc_old_s2cr);
		space.fastrpc_on = false;
	}
	put(&apps_smmu, "smr", SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu, "s2cr", SMMU_S2CR(space.match), space.old_s2cr);
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, space.old_sctlr);
	get(&apps_smmu, "smr", SMMU_SMR(space.match));
	space.on = false;
	/*
	 * The match register and the context are free again, and the Wi-Fi's start or the modem's (board/wifi.c,
	 * board/mpss.c) may take them before the next user of ours comes: that one looks for free ones again, and does
	 * not write its stream over somebody's.
	 */
	space.found = false;
}

/*
 * The DSP's view of our memory is one: the sound's periods and the microphones' buffers behind them
 * (board/mic.c), through the same stream and context. Whoever comes first sets it up, whoever
 * leaves last takes it down. user: 0 the sound, 1 the microphones. With hakios_smmu_lock held.
 */
static uint32_t space_users;

static bool
shared_get(unsigned user)
{
	if (space_users == 0) {
		if (buffer == 0 && kmem_alloc(kernel_map, &buffer, SHARED_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			buffer = 0;
			say("sound: no memory for the DSP's buffers\n");
			return false;
		}
		if (!space.found && !space.passed && !space_find()) {
			return false;
		}
		if (!space.passed && !space.on && !space_on()) {
			space.found = false;    /* (the next try looks for free ones again, as after space_off()) */
			return false;
		}
		buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
		if (space.passed) {
			/* (the periods' and the microphones' only: FastRPC's pages behind them are never given out untranslated) */
			for (unsigned page = 1; page < (BUFFER_BYTES + MIC_BYTES) / 4096; page++) {
				if (kvtophys(buffer + 4096 * page) != kvtophys(buffer) + 4096 * page) {
					say("sound: the DSP's buffers are not one piece of memory, and the stream is not translated\n");
					return false;
				}
			}
		}
	}
	space_users |= 1u << user;
	return true;
}

static void
shared_put(unsigned user)
{
	if (!(space_users & 1u << user)) {
		return;
	}
	space_users &= ~(1u << user);
	if (space_users == 0) {
		space_off();
	}
}

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	bool ok;

	lck_mtx_lock(&hakios_smmu_lock);
	ok = shared_get(1);
	lck_mtx_unlock(&hakios_smmu_lock);
	if (ok) {
		*memory = buffer + BUFFER_BYTES;
		*dsp_address = buffer_address + BUFFER_BYTES;
		*bytes = MIC_BYTES;
	}
	return ok;
}

void
hakios_audio_dsp_memory_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(1);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/*
 * The DSP's FastRPC messages (board/adsp.c, boot-arg adsp_fastrpc) are in memory of ours behind the microphones', and the DSP
 * reaches it on the stream Android's adsprpc gives its compute context banks (0x1b23: the audio stream with its low four bits 3,
 * the DSP taking them from bits 32 to 35 of the address): a second match register sends that stream through the audio context,
 * the same page tables, and only our own buffers are in them. Asked for (stream) before the sound or the microphones start,
 * since both match registers are written when the context is set up.
 */
void
hakios_audio_dsp_fastrpc_stream(bool wanted)
{
	lck_mtx_lock(&hakios_smmu_lock);
	if (wanted && space.on && !space.fastrpc_on) {
		say("sound: the FastRPC stream is asked for too late: the audio stream is through the SMMU already, without it\n");
	} else {
		space.fastrpc_wanted = wanted;
		space.fastrpc_ok = wanted;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
}

bool
hakios_audio_dsp_fastrpc_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	bool ok = false;

	lck_mtx_lock(&hakios_smmu_lock);
	if (!space.fastrpc_wanted) {
		say("sound: no FastRPC memory: the stream was not asked for\n");
	} else if ((apps_smmu.phys == 0 && hakios_board()->smmu.apps == 0) || AUDIO_STREAM == 0) {
		say("sound: no FastRPC memory: the SoC file does not say where the SMMU is, or its audio stream (smmu { })\n");
	} else {
		if (apps_smmu.phys == 0) {
			apps_smmu.phys = hakios_board()->smmu.apps;
		}
		/* (a stream the boot chain lets through untranslated is not made to go through ours: the sound's own buffer is all that is shown then) */
		if (shared_get(2) && (space.passed || !space.fastrpc_on)) {
			say("sound: no FastRPC memory: the SMMU does not send stream %#x through our page tables (%s)\n", FASTRPC_STREAM,
			    space.passed ? "the audio stream is passed untranslated" : "no match register of ours for it");
			shared_put(2);
		} else if (space_users & 1u << 2) {
			*memory = buffer + BUFFER_BYTES + MIC_BYTES;
			*dsp_address = ((AUDIO_ADDRESSES + BUFFER_BYTES + MIC_BYTES) | ((uint64_t)FASTRPC_STREAM_NIBBLE << 32));
			*bytes = FASTRPC_BYTES;
			ok = true;
		}
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return ok;
}

void
hakios_audio_dsp_fastrpc_memory_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(2);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/* What the SMMU has refused the DSP, in the log (nothing when the audio context is not on). */
void
hakios_audio_dsp_memory_faults(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	space_faults();
	lck_mtx_unlock(&hakios_smmu_lock);
}

/* ---- ADM and ASM: the path and the stream --------------------------------------------------------------- */

#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_PLAYBACK                       1
#define ADM_MATRIX_AUDIO_RX                     0
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ADM_BITS                                24      /* (the MI2S port too: MI2S_BITS) */

#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3            0x00010db3u
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2        0x00010d98u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_WRITE_V2                   0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2            0x00010d99u
#define ASM_SESSION_EVENT_RX_UNDERFLOW          0x00010c17u
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define SESSION                                 1
#define STREAM_PORT                             (SESSION << 8 | 1)
#define WRITE_TOKEN                             0x80000000u     /* | the period: what a write's "done" carries back */
#define PCM_CHANNEL_FL                          1
#define PCM_CHANNEL_FR                          2

static volatile bool stopping;          /* the run is ending: whatever plays stops */
static bool mapped, copp_open, stream_open;
static uint32_t map_handle, copp;
static volatile uint32_t returned;      /* the periods the DSP has said it is done with (a bit each) */
static char feeder_event;               /* the feeder waits on it: a write done, or sound after a rest (sound_wake=0: sleeps 2 ms instead) */
static char watch_event;                /* the watcher rests on it while the amplifiers are off and nothing plays */
static volatile bool feeder_parked;     /* no sound for sound_idle seconds: the periods the DSP gives back are not written again */
static volatile uint32_t written_done, underflows, write_errors;
/*
 * boot-arg audio_idle_close=S (default 0: off; the MI2S boards only): S seconds after the feeder parked (and the amplifiers off) the
 * path is closed -- the ASM stream, the ADM device path, the AFE port (0x100e6) and the MI2S bit clock -- so that the LPASS stops
 * servicing a 48 kHz port. The first sound after it is written to the ring as always (darwin_sink never waits) and the feeder opens
 * the path again, as at the start; the watcher starts the amplifiers only once it is open again.
 */
static volatile bool path_closed;               /* the idle path is closed (the periods stay mapped, the pins as they were) */
static volatile uint64_t first_sound_us;        /* when the sound that unparked the feeder came (for the reopen's time) */
static volatile uint64_t reopen_retry_us;       /* after a reopen that failed: no sound is taken before this (the sink drops it) */

/* The DSP's events: the "done" of every write, and underflows. On the link's thread. */
static bool
events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_WRITE_DONE_V2 && (token & WRITE_TOKEN)) {
		if (length >= 16 && payload[3] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&write_errors);
		}
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		OSBitOrAtomic(1u << (token & 31), &returned);
		thread_wakeup((event_t)&feeder_event);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT && (token & WRITE_TOKEN)) {
		/* (a write the DSP refused outright: it answers it as a command) */
		OSIncrementAtomic((volatile SInt32 *)&write_errors);
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		OSBitOrAtomic(1u << (token & 31), &returned);
		thread_wakeup((event_t)&feeder_event);
		return true;
	}
	if (opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		OSIncrementAtomic((volatile SInt32 *)&underflows);
		return true;
	}
	return false;
}

static bool
stream_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, PORT, 0xffff, ADM_TOPOLOGY_NONE, 2, ADM_BITS, RATE,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	struct hakios_apr_answer answer;

	announce("the DSP is given our periods (ASM), a device path to the port (ADM) and a stream routed to it (ASM)");
	/* (the periods stay mapped while the idle path is closed, audio_idle_close: the reopen is the stream and the path only) */
	if (!mapped) {
		if (!command("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
		    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
			return false;
		}
		mapped = true;
		map_handle = answer.words[0];
		say("sound: our %u KB at %#llx are the DSP's handle %#x\n", BUFFER_BYTES / 1024, buffer_address, map_handle);
	}
	if (!command("a device path to the port: playback, no processing, 2 channels of 24 bits at 48 kHz", APR_SVC_ADM, PORT,
	    ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: the device path: REFUSED: %s\n", hakios_apr_status_name(answer.words[0]));
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;        /* (the upper half is reserved) */
	route.copp[0] = (uint16_t)copp;
	say("sound: the device path is open: COPP %u\n", copp);
	if (!command("the stream, opened for writing: 16-bit linear PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0, NULL)) {
		return false;
	}
	stream_open = true;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0, NULL) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz, left and right", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0, NULL) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL);
}

/* The stream and the device path closed, in the vendor's order (q6asm, then q6adm); the periods stay mapped. */
static void
path_close(void)
{
	if (stream_open) {
		command("the stream, closed", APR_SVC_ASM, STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, NULL);
		stream_open = false;
	}
	if (copp_open) {
		command("the device path, closed", APR_SVC_ADM, (uint16_t)copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, NULL);
		copp_open = false;
	}
}

static void
stream_off(void)
{
	uint32_t handle = map_handle;

	path_close();
	if (mapped) {
		command("our periods, unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0, NULL);
		mapped = false;
	}
}

#include "tfadsp.h"

/* ---- the test tone ----------------------------------------------------------------------------------- */

/* 1 kHz at 48 kHz, -20 dBFS (a peak of 3277): one cycle */
static const int16_t tone[48] = {
	0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249,
	3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995, 1638, 1254, 848, 428,
	0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249,
	-3277, -3249, -3165, -3028, -2838, -2600, -2317, -1995, -1638, -1254, -848, -428,
};
static uint32_t tone_at;

extern uint32_t hakios_tfa_soft_below(void);    /* board/speaker.c (tfa9874.h) */

/*
 * The Mi 9T's amplifier has no volume of ours (its script names no field): the samples are turned down instead, as far
 * under full scale as hakios_tfa_soft_below() says -- never less than 18 dB, but for what tfadsp_lift() gives while the DSP
 * measures the coil. Whole 6 dB steps are exact shifts (30 dB is
 * 5 of them: a gain of 1/32, -30.1 dB); inside a step 2^(-x) is taken as 1 - x/2, which is up to 0.5 dB LOUDER than the
 * true curve (at half a step: 0.75 against 0.707) -- never louder than the 18 dB floor, since the floor is a whole step.
 * With the tone at -20 dBFS (3277 peak) the speaker gets at most -50 dBFS (a peak of 102).
 */
static void
soft_attenuate(int16_t *samples, uint32_t count)
{
	uint32_t eighths, gain;

	if (!mi2s) {
		return;
	}
	eighths = hakios_tfa_soft_below();
	if (eighths < HAKIOS_TFA_LEAST_BELOW) {
		eighths = HAKIOS_TFA_LEAST_BELOW;
	}
	eighths -= tfadsp_lift();
	if (eighths >= 8 * 90) {
		bzero(samples, count * 4);
		return;
	}
	gain = 32768u - (eighths % 48) * 32768u / 96u;          /* Q15, 1 down to 0.5 */
	gain >>= eighths / 48;
	for (uint32_t i = 0; i < 2 * count; i++) {
		samples[i] = (int16_t)(((int32_t)samples[i] * (int32_t)gain) >> 15);
	}
	tfadsp_sent(samples, count);
}

static void
period_fill(unsigned period, bool silent)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);

	for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
		int16_t sample = silent ? 0 : tfadsp.wanted ? tfadsp_noise() : tone[tone_at++ % 48];

		samples[2 * frame] = sample;
		samples[2 * frame + 1] = sample;
	}
	soft_attenuate(samples, PERIOD_FRAMES);
	/* the DSP reads memory, not our caches */
	hakios_cache_clean((uintptr_t)samples, (uintptr_t)samples + PERIOD_BYTES);
}

static bool
period_write(unsigned period)
{
	uint32_t write[8] = { (uint32_t)(buffer_address + 4096 * period), (uint32_t)((buffer_address + 4096 * period) >> 32),
		              map_handle, PERIOD_BYTES, period, 0, 0, 0 };

	return hakios_adsp_apr(APR_SVC_ASM, STREAM_PORT, WRITE_TOKEN | period, ASM_DATA_CMD_WRITE_V2, write, sizeof(write), 0, NULL);
}

/*
 * The tone, written period after period as the DSP gives them back, for `ms'; then silence until
 * the DSP has given every period back. What came back and how fast is said.
 */
static bool
play(uint32_t ms, bool amplifiers)
{
	uint64_t began, last_look, ended;
	uint32_t sent = 0, done_before = written_done, healthy_looks = 0;
	bool ok = true, tone_over = false;

	returned = 0;
	tone_at = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill(p, false);
	}
	began = last_look = now_us();
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!period_write(p)) {
			say("sound: the write of period %u could not be sent\n", p);
			return false;
		}
		sent++;
	}
	for (;;) {
		uint32_t back = returned;
		uint64_t now = now_us();

		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (!(back & 1u << p) || tone_over) {
					continue;
				}
				period_fill(p, false);
				if (!period_write(p)) {
					say("sound: the write of period %u could not be sent\n", p);
					ok = false;
					tone_over = true;
					break;
				}
				sent++;
			}
		}
		if (!tone_over && (now - began >= ms * 1000ull || stopping)) {
			tone_over = true;
		}
		if (tone_over && written_done - done_before >= sent) {
			break;
		}
		if (now - began > ms * 1000ull + 2000000) {
			say("sound: THE DSP HAS NOT GIVEN EVERY PERIOD BACK 2 s after the end (%u of %u)\n", written_done - done_before,
			    sent);
			ok = false;
			break;
		}
		if (written_done == done_before && now - began > 1000000) {
			say("sound: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		tfadsp_tick(now, began);
		if (amplifiers && now - last_look >= 200000) {
			last_look = now;
			healthy_looks++;
			if (!hakios_speaker_healthy()) {
				ok = false;
				tone_over = true;
			}
		}
		sleep_ms(2);
	}
	ended = now_us();
	{
		uint32_t done = written_done - done_before;
		uint64_t frames = (uint64_t)done * PERIOD_FRAMES, us = ended - began;

		say("sound: %u periods written, %u given back (%u with an error), %u underflows, in %llu ms: the DSP took %llu frames a "
		    "second%s\n", sent, done, write_errors, underflows, us / 1000, us ? frames * 1000000 / us : 0,
		    amplifiers ? "" : " (the amplifiers off: nothing to hear)");
		if (amplifiers) {
			say("sound: the amplifiers' status looked at %u times while it played\n", healthy_looks);
		}
		if (tfadsp.on) {
			say("sound: tfadsp: %u answers: %u showed the module processing, %u a coil being measured\n", tfadsp.looks, tfadsp.alive,
			    tfadsp.measured);
		}
	}
	return ok;
}

/* ---- sound=4: what Darwin plays ------------------------------------------------------------------------------ */

/*
 * /dev/hakios-audio's writer (the audio server's real-time thread, board/audio.c) puts frames
 * into a ring and does not wait; the feeder, a thread of ours, takes them from there into each
 * period the DSP gives back (and silence when there is nothing), so the stream never stops
 * while the run lasts. The amplifiers are only on while there is sound: the watcher starts them
 * (and fades them in to sound_below) when a write is not silence, and stops them after three
 * seconds of silence or no writes.
 */
#define RING_FRAMES             32768           /* 0.68 s; a power of two, the indices run on and wrap */
#define SILENCE                 8               /* samples no larger than this are silence (as board/audio.c's) */
#define QUIET_BEFORE_OFF_US     3000000ull

static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_head, ring_tail;  /* frames: written by the sink, taken by the feeder */
static volatile uint64_t last_sound_us;         /* when the latest write that was not silence came */
static volatile bool feeder_runs, watcher_runs;
static uint64_t fed_frames, silent_frames, darwin_frames, dropped_frames;
static volatile bool cut_off;                   /* the amplifiers given up on: none of Darwin's sound goes to the DSP */
static volatile uint32_t darwin_peak;              /* the largest sample since the amplifiers last started */
static volatile bool guard_on;                  /* the amplifiers are on: what the guard lets through is heard (declared here for darwin_sink) */

/* From the writer's thread, under board/audio.c's lock: never waits. */
static uint32_t
darwin_sink(const int16_t *frames, uint32_t count)
{
	uint32_t head = ring_head, room = RING_FRAMES - (head - ring_tail), taken = count < room ? count : room;
	bool sound = false;

	if (feeder_parked) {
		/* (the feeder rests: silence is dropped, as it would have been played; the first sound wakes it, and is kept below) */
		for (uint32_t i = 0; i < count * 2 && !sound; i++) {
			int32_t v = frames[i];

			sound = (v < 0 ? -v : v) > SILENCE;
		}
		if (!sound) {
			return count;
		}
		if (path_closed && now_us() < reopen_retry_us) {
			return count;           /* (the path could not be opened a moment ago: dropped, as the ring does on overflow) */
		}
		first_sound_us = now_us();
		feeder_parked = false;
		OSMemoryBarrier();      /* (seen before last_sound_us: idle_close() looks at feeder_parked, the watcher at last_sound_us) */
		last_sound_us = first_sound_us;
		thread_wakeup((event_t)&feeder_event);
		sound = false;
	}
	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

		ring[2 * ((head + i) % RING_FRAMES)] = left;
		ring[2 * ((head + i) % RING_FRAMES) + 1] = right;
		sound |= l > SILENCE || r > SILENCE;
		if (l > darwin_peak || r > darwin_peak) {
			darwin_peak = l > r ? l : r;
		}
	}
	OSMemoryBarrier();
	ring_head = head + taken;
	darwin_frames += taken;
	if (sound) {
		last_sound_us = now_us();
		/*
		 * Woken only while the amplifiers are off: the watcher is then asleep on watch_event and must start them. While they
		 * are on it sleeps to a deadline (the silence check, the 200 ms look), and a write needs no wake-up for that.
		 */
		if (!guard_on) {
			thread_wakeup((event_t)&watch_event);
		}
	}
	return taken;
}

static uint32_t guard_periods;                  /* periods through the guard */

/* tenths of a dB as text: "-5.7" */
static const char *
db_text(char *text, int tenths)
{
	snprintf(text, 16, "%s%d.%d", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10, (tenths < 0 ? -tenths : tenths) % 10);
	return text;
}

/* What the guard has done since it was last said (board/guard.c), as one line; nothing if `quiet'. */
static void
guard_say(const char *when, bool quiet)
{
	struct hakios_guard_report r;
	char t[6][16];

	hakios_guard_take_report(&r);
	if (r.blocks == 0 || quiet) {
		return;
	}
	/* (levels at the speakers: dB under a full-scale square wave at Android's level; gains in dB) */
	say("sound: the guard%s: peaks in %u, out %u (of 32768); gain now %s dB, least %s dB, held down by the 0.2 s/3 s/60 s "
	    "averages in %u/%u/%u of %u periods; peaks limited in %u frames (by %s dB at most); averages %s/%s/%s dB\n",
	    when, r.peak_in, r.peak_out, db_text(t[0], hakios_guard_decibels(r.gain * r.gain >> 30)),
	    db_text(t[1], hakios_guard_decibels(r.least_gain * r.least_gain >> 30)), r.rms_blocks, r.fast_blocks, r.slow_blocks,
	    r.blocks, r.limited_frames, db_text(t[2], hakios_guard_decibels((uint64_t)r.least_peak_gain * r.least_peak_gain >> 2)),
	    db_text(t[3], hakios_guard_decibels(r.rms)), db_text(t[4], hakios_guard_decibels(r.fast)),
	    db_text(t[5], hakios_guard_decibels(r.slow)));
}

/*
 * A period from the ring, the rest of it silence; once the amplifiers have been given up on, all of it
 * silence, and what Darwin wrote is taken from the ring and dropped.
 */
static void
period_fill_darwin(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);
	uint32_t tail = ring_tail, available = ring_head - tail, n = available < PERIOD_FRAMES ? available : PERIOD_FRAMES;
	uint32_t kept = cut_off ? 0 : n;

	OSMemoryBarrier();
	for (uint32_t i = 0; i < kept; i++) {
		samples[2 * i] = ring[2 * ((tail + i) % RING_FRAMES)];
		samples[2 * i + 1] = ring[2 * ((tail + i) % RING_FRAMES) + 1];
	}
	bzero(samples + 2 * kept, (PERIOD_FRAMES - kept) * 4);
	OSMemoryBarrier();
	ring_tail = tail + n;
	/* the guard, on every period, silence too: its filter and its averages go on (board/guard.c) */
	hakios_guard_process(samples, PERIOD_FRAMES);
	/*
	 * (and looked at again after it: the amplifiers given up on while this period was in the guard, it may have gone
	 * through as nothing that reaches the speakers -- HAKIOS_GUARD_SILENT, no limit -- and is not sent)
	 */
	OSMemoryBarrier();
	if (kept != 0 && cut_off) {
		bzero(samples, PERIOD_BYTES);
		kept = 0;
	}
	fed_frames += kept;
	dropped_frames += n - kept;
	silent_frames += PERIOD_FRAMES - kept;
	if (kept != 0 && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(samples, kept);
	}
	guard_periods++;
	soft_attenuate(samples, PERIOD_FRAMES);
	hakios_cache_clean((uintptr_t)samples, (uintptr_t)samples + PERIOD_BYTES);
}

/*
 * audio_idle_close: the path closed, on the feeder's thread, under sound_lock (take_down() takes it after the feeder has stopped).
 * The speaker is off (guard_on is false, the amplifiers stopped when the watcher saw three seconds of silence) and stays as it is: the
 * amplifier is not touched here or in the reopen. Sound that comes while this runs sets feeder_parked false: the close is given up
 * before anything is sent.
 */
static void
idle_close(uint32_t close_s, uint32_t *unsent)
{
	lck_mtx_lock(&sound_lock);
	path_closed = true;             /* (before the look: the watcher does not start the amplifiers on a path closed or closing) */
	OSMemoryBarrier();
	if (!feeder_parked || guard_on || stopping || cut_off) {
		path_closed = false;
		lck_mtx_unlock(&sound_lock);
		return;
	}
	path_close();
	afe_off();
	returned = 0;
	*unsent = 0;
	lck_mtx_unlock(&sound_lock);
	say("sound: idle: path closed after %u s\n", close_s);
}

/* All of the path's flags down (a reopen that did not complete): what was opened is closed again, the periods stay mapped. */
static void
idle_reopen_undo(void)
{
	path_close();
	afe_off();
}

/*
 * The path opened again as at the start (the clock, the AFE's configuration and start, the ASM stream, the ADM path and its
 * route; the periods are still mapped, the pins are as they were), then the periods written -- silence, as at the start: the sound
 * waits in the ring, so it reaches the amplifiers (started by the watcher once this is done) behind the periods queued at the DSP.
 * On the feeder's thread; the sink only queues (or drops, when the ring is full). Nothing here touches the amplifiers. False:
 * not opened (said): everything opened is closed again and the caller rests until the next sound.
 */
static bool
idle_reopen(uint32_t *unsent, uint32_t *sent, uint32_t *failed)
{
	uint64_t began = now_us();
	bool ok;

	lck_mtx_lock(&sound_lock);
	reopening = true;
	ok = !stopping && afe_on();
	if (ok) {
		sleep_ms(20);
		say("sound: %s\n", tdm_clock_runs() ? "THE TDM CLOCK AND FRAME SYNC RUN at the pins" :
		    "THE PINS DO NOT SHOW A RUNNING TDM CLOCK");
		ok = stream_on();
	}
	if (!ok) {
		idle_reopen_undo();
		reopening = false;
		reopen_retry_us = now_us() + 1000000;
		lck_mtx_unlock(&sound_lock);
		say("sound: idle: path NOT reopened after %llu ms (%s): closed again, the next sound after 1 s tries again\n",
		    (now_us() - began) / 1000, stopping ? "the run is ending" : last_write);
		return stopping;        /* (stopping: the loop ends; the path is closed, take_down() finds nothing open) */
	}
	reopening = false;
	returned = 0;
	*unsent = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		bzero((void *)(buffer + 4096 * p), PERIOD_BYTES);
		hakios_cache_clean((uintptr_t)(buffer + 4096 * p), (uintptr_t)(buffer + 4096 * p) + PERIOD_BYTES);
		if (period_write(p)) {
			(*sent)++;
		} else {
			(*failed)++;
			*unsent |= 1u << p;
		}
	}
	/* (the silence that came into the ring while this was done goes: the sound is played from where it begins) */
	{
		uint32_t tail = ring_tail, head = ring_head;

		while (tail != head) {
			int32_t l = ring[2 * (tail % RING_FRAMES)], r = ring[2 * (tail % RING_FRAMES) + 1];

			if (l > SILENCE || l < -SILENCE || r > SILENCE || r < -SILENCE) {
				break;
			}
			tail++;
		}
		ring_tail = tail;
		if (tail != head) {
			last_sound_us = now_us();       /* (so the watcher starts the amplifiers for what waits) */
			thread_wakeup((event_t)&watch_event);
		}
	}
	path_closed = false;
	lck_mtx_unlock(&sound_lock);
	say("sound: idle: path reopened in %llu ms (first sound)\n", (now_us() - first_sound_us) / 1000);
	return true;
}

static void
feeder_thread(__unused void *parameter, __unused wait_result_t result)
{
	hakios_thread_prefer_e(HK_E_AUDIO, "audio feeder");
	uint32_t sent = 0, failed = 0;
	/*
	 * The periods whose write could not be sent (the link found no room at the DSP for five seconds, say): the DSP
	 * never gives those back, so they are written again on the next pass, filled anew. Were they not, every period
	 * that once failed would be gone for good -- and after eight, nothing would be queued at the DSP and nothing
	 * would ever come back to be written: silence until the run ends.
	 */
	uint32_t unsent = 0;

	/*
	 * boot-arg sound_idle=S (default 10; 0: never): after S seconds without sound (and the amplifiers off) the periods the DSP
	 * gives back are not written again; the DSP idles on silence, and the first sound from Darwin (darwin_sink) starts the
	 * writing again at once. boot-arg sound_wake=0 (default 1): the old 2 ms poll in place of waiting for the DSP's "done".
	 *
	 * boot-arg audio_idle_close=S (default 0: off; MI2S boards, needs sound_idle): S seconds after the feeder rests (the amplifiers off)
	 * the ASM stream, the ADM device path, the AFE port (AFE_PORT_CMD_DEVICE_STOP) and the MI2S bit clock are closed, in that order;
	 * the first sound after it opens them again as at the start (darwin_sink queues it meanwhile, never waits; the amplifiers are
	 * started by the watcher only afterwards, and never touched by the close). Said: "sound: idle: path closed after S s" and
	 * "sound: idle: path reopened in N ms (first sound)"; a reopen that fails is said, the path closed again, tried again at the next
	 * sound after a second.
	 */
	uint32_t idle_s = 10, wake = 1, close_s = 0;
	uint64_t fed_from, parked_since = 0;

	PE_parse_boot_argn("sound_idle", &idle_s, sizeof(idle_s));
	PE_parse_boot_argn("sound_wake", &wake, sizeof(wake));
	PE_parse_boot_argn("audio_idle_close", &close_s, sizeof(close_s));
	if (close_s != 0 && (!mi2s || idle_s == 0)) {
		say("sound: audio_idle_close=%u is not used: %s\n", close_s, !mi2s ? "only the MI2S boards" : "the feeder never rests (sound_idle=0)");
		close_s = 0;
	} else if (close_s != 0) {
		say("sound: audio_idle_close=%u: the path is closed %u s after the feeder rests\n", close_s, close_s);
	}
	path_closed = false;
	reopen_retry_us = 0;
	feeder_parked = false;
	fed_from = now_us();
	returned = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill_darwin(p);
		if (period_write(p)) {
			sent++;
		} else {
			failed++;
			unsent |= 1u << p;
		}
	}
	while (!stopping) {
		uint32_t back = returned, due;
		static bool was_on;

		if (guard_on && !was_on) {
			guard_say("", true);    /* (what it did to the silence meanwhile is of no interest) */
			guard_periods = 0;
		} else if (was_on && !guard_on) {
			guard_say(" until the amplifiers stopped", false);
		} else if (guard_on && guard_periods >= 250) {
			guard_say(", 5 s", false);
			guard_periods = 0;
		}
		was_on = guard_on;
		uint64_t sounded = last_sound_us, now = now_us();

		if (sounded < fed_from) {
			sounded = fed_from;             /* (counted from the feeder's start: no sound yet is not "long ago") */
		}
		if (idle_s != 0 && !feeder_parked && !guard_on && now > sounded && now - sounded > (uint64_t)idle_s * 1000000) {
			feeder_parked = true;
			parked_since = now;
			ring_tail = ring_head;          /* (what is in the ring is silence) */
			say("sound: no sound for %u s and the amplifiers off: the feeder rests until Darwin plays\n", idle_s);
		}
		if (feeder_parked && close_s != 0 && !path_closed && !cut_off && !guard_on && now > parked_since &&
		    now - parked_since > (uint64_t)close_s * 1000000) {
			idle_close(close_s, &unsent);
			parked_since = now_us();
		}
		if (!feeder_parked && path_closed && !stopping) {
			if (!idle_reopen(&unsent, &sent, &failed)) {
				/* (back to rest: what was queued is dropped; the next sound after the back-off tries again) */
				ring_tail = ring_head;
				parked_since = now_us();
				feeder_parked = true;
			}
			continue;
		}
		if (feeder_parked) {
			/* (the periods the DSP gives back stay in `returned' and `unsent' until the sound comes) */
			assert_wait_timeout((event_t)&feeder_event, THREAD_UNINT, 500, NSEC_PER_MSEC);
			if (!feeder_parked || stopping) {
				thread_wakeup((event_t)&feeder_event);
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
		}
		/* (filled anew also when it is one that could not be sent: not Darwin's sound of long ago, nor any once given up on) */
		due = (back | unsent) & ((1u << PERIODS) - 1);
		for (unsigned p = 0; p < PERIODS; p++) {
			if (due & 1u << p) {
				period_fill_darwin(p);
				if (period_write(p)) {
					sent++;
					unsent &= ~(1u << p);
				} else {
					failed++;
					unsent |= 1u << p;
				}
			}
		}
		if (wake == 0 || unsent != 0) {
			sleep_ms(2);
		} else {
			assert_wait_timeout((event_t)&feeder_event, THREAD_UNINT, 10, NSEC_PER_MSEC);
			if (returned != 0 || stopping) {
				thread_wakeup((event_t)&feeder_event);  /* (one came back meanwhile) */
			}
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	say("sound: the feeder stops: %u periods written (%u could not be sent), %u given back (%u with an error), %u underflows; "
	    "from Darwin %llu frames came, %llu went to the DSP, %llu were dropped (the amplifiers given up on), %llu of silence "
	    "filled in\n", sent, failed, written_done, write_errors, underflows, darwin_frames, fed_frames, dropped_frames, silent_frames);
	feeder_runs = false;
	thread_terminate(current_thread());
}

/* The amplifiers' level as the guard is to reckon with it (sound_guard_as: louder than it is, for a test). */
static void
guard_level(uint32_t level_below)
{
	if (mi2s) {
		/* (always as with the protection's louder level, there or not: the guard is never behind it) */
		level_below = level_below > tfadsp.louder ? level_below - tfadsp.louder : 0;
		level_below = level_below > HAKIOS_TFA_GUARD_LOWER ? level_below - HAKIOS_TFA_GUARD_LOWER : 0;
	}
	hakios_guard_attenuation(level_below < guard_as ? level_below : guard_as);
}

/*
 * The amplifiers are off. The guard goes on at their level all the same: what it lets through now reaches them
 * 160 ms later, behind the periods queued at the DSP, and if that is sound, they will have been started by then
 * (70 ms after it comes). While they are off nothing but silence comes, and the averages fall as a speaker cools.
 * Only when nothing can be heard at all -- Darwin's volume at 0 (it writes silence), the amplifiers given up on
 * (give_up(): silence is sent in place of Darwin's sound) -- is the guard told so. HAKIOS_GUARD_SILENT holds
 * nothing back, so Darwin's sound never goes through it to amplifiers that may still be on.
 */
static void
guard_off(bool unheard)
{
	guard_on = false;
	if (unheard) {
		hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
	}
}

/*
 * The amplifiers given up on, for the rest of the run: their power-down may not have read back (board/speaker.c
 * tries it again, here every 200 ms), so from now on none of Darwin's sound goes to the DSP -- silence in its
 * place -- and only then is the guard told that nothing reaches the speakers.
 */
static void
give_up(void)
{
	if (!cut_off) {
		say("sound: THE AMPLIFIERS ARE GIVEN UP ON: silence goes to the DSP in place of what Darwin plays, until the run ends\n");
	}
	cut_off = true;
	OSMemoryBarrier();
	guard_off(true);
}

/*
 * The amplifiers on while there is sound, at the volume Darwin has set (hakios_audio_volume(): how
 * far under the loudest, sound_below under Android's level), and off while Darwin's volume is 0;
 * their status looked at every 200 ms while they are on. On the sound's thread.
 */
static void
watch(void)
{
	bool on = false, given_up = false, muted = false;
	uint64_t last_look = 0, last_monitor = 0, on_since = 0;
	uint32_t starts = 0, changes = 0, generation = 0, extra = 0, monitor = 0, monitor_looks = 0;

	uint32_t watch_rest = 1;                /* boot-arg sound_watch_rest=0 (default 1): look every 5 ms for ever, as before */
	uint32_t amp_watch_poll = 0;            /* boot-arg amp_watch_poll=1: the 5 ms look while the amplifiers are on, as before */

	PE_parse_boot_argn("sound_watch_rest", &watch_rest, sizeof(watch_rest));
	PE_parse_boot_argn("amp_watch_poll", &amp_watch_poll, sizeof(amp_watch_poll));
	guard_level(below);                     /* (from the first sample on: see guard_off()) */

	while (!stopping) {
		/*
		 * When the latest sound came, then the time: in that order. The other way round, a write that came between
		 * the two looks (on the writer's thread, at any moment) would be one from after `now', and `now - sounded'
		 * would wrap to centuries -- "three seconds of silence", and the amplifiers stopped in the middle of the
		 * sound. (And should one still seem to come from later than now, it is taken as just now.)
		 */
		uint64_t sounded = last_sound_us, now = now_us();
		uint32_t extra_now, generation_now;
		bool muted_now;

		if (sounded > now) {
			sounded = now;
		}
		OSMemoryBarrier();      /* (path_closed below is read after `sounded': pairs with idle_close() and darwin_sink()) */

		if (hakios_audio_volume(&extra_now, &muted_now, &generation_now) && generation_now != generation) {
			generation = generation_now;
			extra = extra_now;
			muted = muted_now;
			changes++;
			say("sound: Darwin sets the volume: %s%u.%03u dB under the loudest, which is %u.%03u dB under Android's level%s\n",
			    muted ? "muted (0), " : "", extra / 8, extra % 8 * 125, below / 8, below % 8 * 125,
			    on ? (muted ? ": the amplifiers are stopped" : ": the amplifiers follow") : "");
			if (muted) {
				guard_off(true);
				if (on) {
					hakios_speaker_stop();
					on = false;
					if (!hakios_speaker_healthy()) {
						give_up();      /* (the stop failed: both were powered down at once) */
						given_up = true;
					}
				}
			} else if (on && !hakios_speaker_volume(below + extra, 1)) {
				give_up();
				on = false;
				given_up = true;
			} else if (!given_up) {
				guard_level(below + extra);
			}
		}
		if (!on && !given_up && !muted && !path_closed && sounded != 0 && now - sounded < 100000) {
			say_when("Darwin plays: the amplifiers are started");
			starts++;
			darwin_peak = 0;
			tfadsp.trusted = false;         /* (measured anew after each start, which is no fall) */
			tfadsp.streak = 0;
			if (!hakios_speaker_start() || !hakios_speaker_volume(below + extra, 1)) {
				say("sound: THE AMPLIFIERS DID NOT START\n");
				give_up();
				given_up = true;
				last_look = now_us();
			} else {
				on = true;
				guard_on = true;
				last_look = on_since = now_us();
				last_monitor = 0;
				monitor_looks = 0;
				/* (what is written now is heard after the periods already queued at the DSP: PERIODS x 20 ms) */
				say("sound: the amplifiers are up %llu ms after the first write that was not silence; that write reaches "
				    "them %u ms after it was made, behind the periods queued at the DSP\n", (last_look - sounded) / 1000,
				    PERIODS * PERIOD_FRAMES / 48);
			}
		} else if (on && now - sounded > QUIET_BEFORE_OFF_US) {
			say_when("three seconds of silence: the amplifiers are stopped");
			say("sound: what Darwin wrote while they were on peaked at %u%% of full scale (%u)\n", darwin_peak * 100 / 32768,
			    darwin_peak);
			guard_off(false);
			hakios_speaker_stop();
			on = false;
			if (!hakios_speaker_healthy()) {
				give_up();              /* (the stop failed: both were powered down at once) */
				given_up = true;
				last_look = now_us();
			}
		} else if (given_up && now - last_look >= 200000) {
			/* a power-down that did not read back, tried again (nothing, once it has) */
			last_look = now;
			hakios_speaker_stop();
		} else if (on && now - last_look >= 200000) {
			last_look = now;
			if (!hakios_speaker_healthy()) {
				give_up();
				on = false;
				given_up = true;
			} else if (now - last_monitor >= 1000000) {
				/* the amplifiers' temperature and the battery as they see it, every second: a reduction if Android's table asks for one */
				uint32_t wanted;

				last_monitor = now;
				wanted = hakios_speaker_monitor(monitor_looks++ % 10 == 0);
				if (wanted != monitor) {
					say("sound: the amplifiers' watch asks for %u.%03u dB less (it was %u.%03u)\n", wanted / 8, wanted % 8 * 125,
					    monitor / 8, monitor % 8 * 125);
					monitor = wanted;
					hakios_guard_monitor(monitor);
				}
			}
		}
		if (on) {
			tfadsp_tick(now_us(), on_since);
		}
		if (watch_rest != 0 && !on && !given_up && now > sounded && now - sounded > 1000000) {
			/* the amplifiers off and no sound for a second: darwin_sink() wakes this when some comes (volume changes within 100 ms) */
			assert_wait_timeout((event_t)&watch_event, THREAD_UNINT, 100, NSEC_PER_MSEC);
			if (last_sound_us != sounded || stopping) {
				thread_wakeup((event_t)&watch_event);
			}
			thread_block(THREAD_CONTINUE_NULL);
		} else if (amp_watch_poll != 0) {
			sleep_ms(5);
		} else {
			/*
			 * Event-driven, as the vendor stacks are (the Awinic/TFA drivers and the q6 period events): nothing is looked at
			 * every 5 ms. The watcher sleeps to the next thing that has to be looked at: the 200 ms status look of the
			 * amplifiers (their fault check, kept exactly as it was), the silence that stops them three seconds after the
			 * latest sound, or the 100 ms backstop, which catches a Darwin volume change (that one is not signalled). The
			 * first sound while they are off wakes it at once (darwin_sink()); the check after the wait closes the race.
			 */
			uint64_t t = now_us(), next = t + 100000;

			if (on) {
				if (last_look + 200000 < next) {
					next = last_look + 200000;
				}
				if (tfadsp.on && t + TFADSP_LOOK_US < next) {
					next = t + TFADSP_LOOK_US;
				}
				if (sounded + QUIET_BEFORE_OFF_US + 1000 < next) {
					next = sounded + QUIET_BEFORE_OFF_US + 1000;   /* (1 ms past it: the silence test is `>') */
				}
			} else if (given_up && last_look + 200000 < next) {
				next = last_look + 200000;                         /* (the power-down retry) */
			}
			if (next > t) {
				assert_wait_timeout((event_t)&watch_event, THREAD_UNINT, (uint32_t)((next - t + 999) / 1000), NSEC_PER_MSEC);
				if (stopping || (!on && last_sound_us != sounded)) {
					thread_wakeup((event_t)&watch_event);      /* (sound that came before the wait: not slept through) */
				}
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
	guard_off(true);
	say("sound: the watcher stops; the amplifiers were started %u times, Darwin set the volume %u times%s\n", starts, changes,
	    given_up ? ", and the amplifiers were then given up on" : "");
	watcher_runs = false;
}

/* ---- the whole ---------------------------------------------------------------------------------------- */

static bool running, taken_down;

static void
take_down(void)
{
	stopping = true;
	thread_wakeup((event_t)&watch_event);   /* (the watcher may be asleep to a deadline: it looks at `stopping' now, not in 100 ms) */
	if (level >= 4) {
		hakios_audio_set_sink("nothing", NULL);
	}
	/*
	 * The feeder and the watcher stop on `stopping'. One started while this waited for sound_lock (the setup holds it, and
	 * looked at `stopping' just before) is waited for again with the lock let go, and the sink taken back again.
	 */
	for (unsigned again = 0; ; again++) {
		for (unsigned ms = 0; ms < 3000 && (feeder_runs || watcher_runs); ms++) {
			sleep_ms(1);
		}
		lck_mtx_lock(&sound_lock);
		if (!(feeder_runs || watcher_runs) || again == 1) {
			break;
		}
		lck_mtx_unlock(&sound_lock);
	}
	if (level >= 4) {
		hakios_audio_set_sink("nothing", NULL);
	}
	if (running && !taken_down) {
		taken_down = true;
		hakios_speaker_stop();
		stream_off();
		afe_off();
		tfadsp_unload();
		pins_off();
		lck_mtx_lock(&hakios_smmu_lock);
		shared_put(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_adsp_apr_events(NULL);
		say("sound: everything of the sound's is stopped and put back\n");
	}
	lck_mtx_unlock(&sound_lock);
}

static void
sound_thread(__unused void *parameter, __unused wait_result_t result)
{
	const uint8_t *acf = NULL;
	uint64_t acf_size = 0;
	bool ok = false;

	lck_mtx_lock(&sound_lock);
	if (taken_down) {
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 4) {
		say("sound: level 4: what Darwin plays, through the port, a stream and the amplifiers, until the run ends\n");
	} else {
		say("sound: level %u: %s, for %u s\n", level, level == 1 ? "the speakers' TDM port" : level == 2 ?
		    "the port and a stream with a test tone, the amplifiers off" :
		    "the port, a stream with a test tone, and the amplifiers", seconds);
	}
	if (level >= 3) {
		acf = hakios_adsp_fw_file(mi2s ? "tfa9874.seq" : "aw882xx_acf.bin", &acf_size);
		if (acf == NULL && mi2s) {
			say("sound: no tfa9874.seq in fw/ of the image: the TFA9874's power-up script, written from a trace of Android's "
			    "driver (board/tfa9874.h says how): the amplifier is not started without it\n");
			goto out;
		}
		if (acf == NULL) {
			say("sound: no aw882xx_acf.bin in fw/ of the small image nor /fw of the root: put the phone's "
			    "/vendor/firmware/aw882xx_acf.bin into firmware/BOARD/fw/ (iOS 26/27) or fw-audio/ (16.5)\n");
			goto out;
		}
	}
	if (level >= 2) {
		lck_mtx_lock(&hakios_smmu_lock);
		ok = shared_get(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		if (!ok) {
			goto out;
		}
		ok = false;
		hakios_adsp_apr_events(events);
	}
	announce("the TDM pins (the board's speaker { } sound-pins) to the interface, as Android's active state has them");
	pins_on();
	if (!afe_on()) {
		goto out;
	}
	sleep_ms(20);
	say("sound: %s\n", tdm_clock_runs() ? "THE TDM CLOCK AND FRAME SYNC RUN at the pins" :
	    "THE PINS DO NOT SHOW A RUNNING TDM CLOCK");
	if (level == 1) {
		/* (the run's end waits for this under sound_lock: it is not held past it) */
		for (uint64_t ms = 0; ms < seconds * 1000ull && !stopping; ms += 10) {
			sleep_ms(10);
		}
		ok = true;
		goto out;
	}
	if (!stream_on()) {
		goto out;
	}
	if (level == 2 && tfadsp.wanted != 0) {
		hakios_speaker_stop();  /* (never started: held in reset, whatever the tone and the module do) */
	}
	if (level == 4) {
		thread_t feeder;

		announce("the amplifiers, set up from Android's Music profile, powered down until Darwin plays");
		if (!hakios_speaker_prepare(acf, acf_size)) {
			goto out;
		}
		hakios_adsp_fw_free(acf, acf_size);
		acf = NULL;
		if (stopping) {
			/* (the run ended while this was being set up: take_down() waits for the lock, and puts it all back) */
			say("sound: the run has ended: Darwin's sound is not started\n");
			goto out;
		}
		feeder_runs = true;
		if (kernel_thread_start(feeder_thread, NULL, &feeder) != KERN_SUCCESS) {
			feeder_runs = false;
			say("sound: no thread for the feeder\n");
			goto out;
		}
		thread_deallocate(feeder);
		watcher_runs = true;
		hakios_audio_set_sink("the speakers (the audio DSP, board/sound.c)", darwin_sink);
		say("sound: WHAT DARWIN PLAYS GOES TO THE SPEAKERS from here on, %u.%03u dB under Android's level, until the run ends\n",
		    below / 8, below % 8 * 125);
		say("sound: through the guard (board/guard.c): %u.%03u dB of gain first (sound_gain), then high-pass at 200 Hz; peaks "
		    "3 dB, the 0.2 s/3 s/60 s power 6/9/12 dB under full scale at Android's level\n", gain / 8, gain % 8 * 125);
		if (guard_as < below) {
			say("sound: sound_guard_as=%u: FOR A TEST the guard reckons the amplifiers %u.%03u dB under Android's level, louder "
			    "than they are, and holds back as much as it would there\n", guard_as, guard_as / 8, guard_as % 8 * 125);
		}
		lck_mtx_unlock(&sound_lock);
		watch();
		thread_terminate(current_thread());
	}
	if (level >= 3) {
		/* the clock runs (the port is started, the stream as well): the amplifiers can lock to it */
		announce("the amplifiers, set up from Android's Music profile, then started at the lowest volume");
		if (!hakios_speaker_prepare(acf, acf_size) || !hakios_speaker_start()) {
			goto out;
		}
	}
	/* (the amplifiers are faded in before the tone begins: they fade in on silence, and the tone starts at that level) */
	if (level >= 3 && !hakios_speaker_volume(below, 50)) {
		goto out;
	}
	if (level >= 3) {
		say("sound: THE TONE PLAYS NOW for %u s: 1 kHz at -20 dBFS, both speakers, %u.%03u dB under Android's level\n",
		    seconds, below / 8, below % 8 * 125);
	}
	say_when("the tone begins");
	ok = play(seconds * 1000, level >= 3);
	say_when("the tone has ended");
	space_faults();
out:
	if (acf != NULL) {
		hakios_adsp_fw_free(acf, acf_size);
	}
	lck_mtx_unlock(&sound_lock);
	take_down();
	say("sound: %s; last: %s\n", ok ? "LEVEL DONE" : "STOPPED SHORT", last_write);
	thread_terminate(current_thread());
}

void
hakios_sound_dsp_up(void)
{
	thread_t thread;

	uint32_t tone = 0;

	if (PE_parse_boot_argn("audio_tone", &tone, sizeof(tone)) && tone == 1 && !PE_parse_boot_argn("sound", &level, sizeof(level))) {
		/* audio_tone=1: the test tone through the amplifier, 2 s, at the quietest the sound_below default gives (sound=3) */
		level = 3;
		seconds = 2;
		PE_parse_boot_argn("sound_secs", &seconds, sizeof(seconds));
		/* (a short tone: the first run of an amplifier nobody has heard from this kernel is listened to, not left playing) */
		if (seconds == 0 || seconds > 5) {
			say("sound: audio_tone=1: sound_secs=%u is not 1 to 5: 2 s\n", seconds);
			seconds = 2;
		}
		say("sound: audio_tone=1: sound=3, the 1 kHz tone, %u s\n", seconds);
	} else {
		/* (the davinci, "adsp-sm7150" without the AW88261s: sound=4 unless sound=0, 2026-12-12, logs/211228-run.log) */
		level = hakios_board_has(HAKIOS_HAS_ADSP_SM7150) && !hakios_board_has(HAKIOS_HAS_SPEAKER_AW88261) ? 4 : 0;
		PE_parse_boot_argn("sound", &level, sizeof(level));
		if (level == 0) {
			return;
		}
	}
	mi2s = hakios_board_has(HAKIOS_HAS_ADSP_SM7150) && !hakios_board_has(HAKIOS_HAS_SPEAKER_AW88261);
	if (!mi2s && !hakios_board_has(HAKIOS_HAS_SPEAKER_AW88261)) {
		/* what the DSP is told here is for those amplifiers and their wiring */
		say("sound: disabled: this board's board.dts lists no \"speaker-aw88261\" nor \"adsp-sm7150\"\n");
		level = 0;
		return;
	}
	if (mi2s) {
		below = HAKIOS_TFA_LEAST_BELOW;
		gain = HAKIOS_TFA_GAIN;
		bzero(&tfadsp, sizeof(tfadsp));
		/* boot-arg tfadsp=0 (default 1 for Darwin's sound): no NXP speaker protection on the DSP, and never louder than 18 dB under full scale; 2: every look is said */
		tfadsp.wanted = level == 4;
		PE_parse_boot_argn("tfadsp", &tfadsp.wanted, sizeof(tfadsp.wanted));
		{
			/* boot-arg tfadsp_below=N (72 to 144, default 96: 12 dB), with tfadsp: eighths of a dB under full scale while the coil is measured */
			uint32_t least = HAKIOS_TFA_PROTECTED_BELOW;

			PE_parse_boot_argn("tfadsp_below", &least, sizeof(least));
			least = least < HAKIOS_TFA_GUARD_LOWER ? HAKIOS_TFA_GUARD_LOWER : least;        /* (the guard cannot reckon with less) */
			tfadsp.louder = tfadsp.wanted != 0 && least < HAKIOS_TFA_LEAST_BELOW ? HAKIOS_TFA_LEAST_BELOW - least : 0;
		}
		/* boot-arg tfadsp_fault=N, a test after 3 s (of the louder level): 1 stops the feedback port, 2 bypasses the protection */
		PE_parse_boot_argn("tfadsp_fault", &tfadsp.fault, sizeof(tfadsp.fault));
		PE_parse_boot_argn("sound_clk_attr", &mi2s_clock_attribute, sizeof(mi2s_clock_attribute));
		say("sound: the Mi 9T: the primary MI2S (AFE port %#x) to a TFA9874 (board/tfa9874.h); the amplifier is never louder than "
		    "18 dB under full scale, or %u eighths of a dB while its coil is measured\n", MI2S_PORT,
		    HAKIOS_TFA_LEAST_BELOW - tfadsp.louder);
	}
	if (hakios_board()->pins.tlmm == 0 || hakios_board()->smmu.apps == 0) {
		say("sound: disabled: the SoC file does not say where the pins and the SMMU are (pins { }, smmu { })\n");
		level = 0;
		return;
	}
	tlmm.phys = hakios_board()->pins.tlmm;
	tlmm.size = hakios_tlmm_span(hakios_board());
	apps_smmu.phys = hakios_board()->smmu.apps;
	if (level > 4) {
		level = 4;
	}
	PE_parse_boot_argn("sound_secs", &seconds, sizeof(seconds));
	PE_parse_boot_argn("sound_below", &below, sizeof(below));
	if (below > HAKIOS_AUDIO_BELOW_MOST) {
		/*
		 * Further under than the amplifiers go is as far as they go. Not left as it was: sound=4 adds Darwin's own
		 * volume to it (up to HAKIOS_AUDIO_BELOW_MOST, from any process), and a sum past 32 bits -- a sound_below of -8,
		 * say, which reads as 0xfffffff8 -- would wrap to a level near Android's loudest: Darwin turning it down
		 * would turn the speakers up.
		 */
		below = HAKIOS_AUDIO_BELOW_MOST;
	}
	/* boot-arg sound_pause=MS: the pause after each step is said, for the loader to note it (default 1000; 0: none) */
	PE_parse_boot_argn("sound_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("sound_guard_as", &guard_as, sizeof(guard_as));
	PE_parse_boot_argn("sound_gain", &gain, sizeof(gain));
	if (gain > HAKIOS_GUARD_MAX_GAIN) {
		gain = HAKIOS_GUARD_MAX_GAIN;
	}
	hakios_guard_configure(true, gain);
	if (level >= 2 && level <= 3 && seconds > (tfadsp.wanted ? 20 : 3)) {
		seconds = tfadsp.wanted ? 20 : 3;       /* the test tone: three seconds at most (the protection's noise: 20) */
	}
	/* (a DSP started again after it gave up -- board/adsp.c, adsp_restart -- finds the sound taken down: made ready afresh) */
	stopping = false;
	taken_down = false;
	running = true;
	if (kernel_thread_start(sound_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		say("sound: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

void
hakios_sound_dsp_down(void)
{
	if (running) {
		take_down();
	}
}

void
hakios_sound_quiesce(void)
{
	hakios_speaker_quiesce();
}
