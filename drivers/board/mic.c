/*
 * The microphones on a WCD938x codec, through the audio DSP. The codec's reset pin is the board's
 * mic { }, the LPASS blocks the SoC file's lpass { }. The numbers below were found on the first phone,
 * from Android's own live device tree, its mixer paths (fw-audio/android/) and the vendor's open kernel (techpack/audio: asoc/codecs/bolero/, asoc/codecs/wcd938x/,
 * soc/swr-mstr-ctrl.c, soc/pinctrl-lpi.c, dsp/q6afe.c, asoc/codecs/audio-ext-clk-up.c). Nothing
 * here happens unless boot-arg mic=N asks for it, with adsp=1 (board/adsp.c), which calls
 * hakios_mic_dsp_up() once the DSP's audio services are up.
 *
 * The main microphone under Android (mixer paths "handset-mic" = "amic1", "audio-record"): the
 * analog microphone at ADC1 of the WCD938x codec, whose samples go over SoundWire (the TX master
 * of the LPASS's digital codec, "bolero") into decimator 1 of the TX macro, out of it through the
 * codec DMA interface TX_CDC_DMA_TX_3, the AFE's port, into a stream that is read (ASM). Before any
 * of it: the LPASS's own clocks, which the DSP gives out (Android's audio-ref-clk nodes):
 *   lpass_core_hw_vote   AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, block 3 ("LPASS_HW_MACRO")
 *   lpass_audio_hw_vote  the same, block 4 ("LPASS_HW_DCODEC")
 *   tx_core_clk          AFE clock 0x30c at 19.2 MHz (qcom,codec-lpass-clk-id, -ext-clk-freq)
 *   tx_npl_clk           AFE clock 0x30d at 19.2 MHz
 * Without them the macros' registers are not to be touched at all: an access to a block without
 * its clock may hang the bus.
 *
 *   mic=1    a look: the votes and the two clocks asked for, then -- only if all four were given --
 *            the registers of the TX and VA macros, of the TX SoundWire master, of the LPASS pins
 *            the master uses and of the codec's reset pin read (nothing written to any of them);
 *            then the clocks and the votes given back
 *   mic=2    ... and the codec brought up far enough to answer on SoundWire, nothing of it set:
 *            its supplies as the boot chain leaves them (L18B and BoB are on: the codec answers; nothing
 *            of the PMICs is touched), its reset released (GPIO83 low 20 us, then high, 16 mA:
 *            msm-cdc-pinctrl's two states), the master's pins to their active state (LPASS GPIOs
 *            0, 1, 2, 14: function 1, 2 mA, slew rate 1; the clock without a pull, the data with a
 *            keeper), the TX macro's clocks as tx_macro_tx_va_mclk_enable() starts them (bolero's
 *            "fs-gen-sequence" in the VA macro, FREQ_MCLK, MCLK_CONTROL, FS_CNT_CONTROL, the
 *            SoundWire clock with a reset), the master started as swrm_runtime_resume() and
 *            swrm_master_init() start it (the frame 50 rows x 2 columns, auto-enumeration, its
 *            interrupts' masks), the codec's TX device waited for (ID 0x000d01170223, the tree's
 *            wcd938x-tx-slave) and its chip ID read over SoundWire. Then all of it undone, in reverse:
 *            the codec back in reset, the pins and registers as they were found
 *   mic=3    ... and the main microphone listened to for mic_secs seconds (default 10, at most 600)
 *            the way Android records from it: the codec set up as wcd938x_bind() and
 *            wcd938x_init_reg() set it up (its interrupts as edges, the mic biases' 2750 mV, its
 *            bias and sleep registers); the DSP's side (a stream read through our memory, ASM
 *            session 2; a device path for recording, ADM; the codec DMA port TX_CDC_DMA_TX_3, AFE
 *            port 0xB037, 48 kHz, 16 bits, one channel: decimator 1); the TX macro's decimator 1 fed
 *            from SWR_MIC0 (the mixer controls "TX DEC1 MUX" SWR_MIC, "TX SMIC MUX1" SWR_MIC0, and
 *            tx_macro_enable_dec()); "MIC BIAS1" and ADC1 in "low power" mode, "ADC1 Volume" 6 (Xiaomi's
 *            mixer paths); the SoundWire port with the bus as Android has it for its handset
 *            microphones (see datapath_on()); then the decimator unmuted after 200 ms and its
 *            filter settled after 300 ms, as tx-macro's delayed work does. Each second's level goes
 *            to the log; with rec_sound=N rec_sound_mic=1 the samples go into the recording that
 *            ./bench sound fetches. Every register write is read back (a few registers that read 0
 *            whatever is written, as on Android, are said so); any mismatch or a DSP command
 *            refused stops it all. Tests: mic_input=0 (decimator 1 fed from ZERO: exact silence),
 *            mic_adc=0 (ADC1 left off), mic_test=1 (no mic bias), mic_test=2 (ADC1's input held),
 *            mic_main=1 (the bus and ports of Android's one-microphone tables: a tone, not the room),
 *            mic_tap=1 with haptic=5 (the vibration motor from 2 s to 3 s of listening, once in a run:
 *            the motor's 175.5 Hz in the samples)
 *
 * What is asked for is given back at the end, and before the DSP is shut down (hakios_mic_dsp_down()).
 *
 * The Mi 9T (davinci: an SM7150 with a WCD937x codec and bolero's older macros, mic_sm7150.h) takes the same boot-arg, all four
 * levels (a higher one runs as 4, and says so). The board and SoC files carry nothing of its
 * audio wiring yet, so the blocks, pins and reset are mic_sm7150.h's, taken only on that board. What differs from the WCD938x
 * above: one LPASS vote (block 3: the TX macro's core clock 0x30c and NPL clock 0x30d at 19.2 MHz); the codec's reset is
 * LPASS pin gpio24, not a pin of the main controller; the SoundWire pins gpio18, 19, 20 (functions 2, 3, 2, 8 mA, bus hold)
 * and bolero's two slew registers; no VA macro (its clock is not asked for) and no HCTL; the TX device's ID 0x01170223 (its
 * upper bits are said, not judged); the codec's variant read from its efuse.
 *   mic=1          the TX macro, the SoundWire pins, the reset pin and the slew registers read; nothing written, and each block
 *                  said before its first read, so that a log that stops names the block that stopped it
 *   mic=2          the supply (mic_vreg), the reset, the pins, the macro's clocks, the master, the codec's TX device waited for
 *                  and its chip ID and variant read over SoundWire; nothing of the codec set; then all undone
 *   mic_vreg=1     before the reset is released, the codec's supply L10A (ldoa10) voted to 1.8 V, HPM, on (never switched off
 *                  here: the Bluetooth chip's I/O rail is the same one); 0, the default: the supplies are as the boot chain
 *                  left them
 *   mic_slew=0     bolero's two SoundWire slew registers (0x62b6f000, 0x62b6f004: 0x3333, 0xf in Android's tree) neither read
 *                  nor written, at both levels; the default 1 reads them at mic=1, and at mic=2 writes them as Android
 *                  does and puts them back
 *   mic=3          listened to for mic_secs seconds (default 3 here, at most 600), as Android's machine driver, wcd937x, tx-macro,
 *                  the SoundWire master and the AFE do it for "handset-mic" (the Mi 9T's mixer paths are not on this disk: the route is
 *                  the device tree's and the drivers'): the codec set up as wcd937x_bind() and wcd937x_init_reg() set it up
 *                  (interrupts as edges, MIC BIAS1 and 3 at 2750 mV, 2 at 1800 mV; MIC BIAS and ADC clocks, bias, sleep, over-current
 *                  and surge registers); the DSP's side (ASM session 2 read through our memory, an ADM live-recording path, the codec
 *                  DMA port TX_CDC_DMA_TX_3 = AFE port 0xb037, 48 kHz, 16 bits, one channel); then in DAPM's order for a capture:
 *                  "MIC BIAS1"; TX macro decimator 0 fed from "TX SMIC MUX0" ADC0 (SWR_MIC), the analog-mic bit, 48 kHz, muted, on,
 *                  the high-pass at 150 Hz while it settles; the gain ("ADC1 Volume", mic_gain), ADC1 and its request
 *                  (wcd937x_codec_enable_adc(), wcd937x_enable_req()); the SoundWire port as swr-mstr-ctrl.c writes it (the codec's port 0 to the master's port 2
 *                  channel 1, interval 3, offsets 1 0 from swrm_port_config.h's sm6150 table, lane 0, written into the bank not in
 *                  use, the 50 x 16 frame, the bank switch, then the other bank); then, in the stream's time, the filter and hold
 *                  let go at 50 ms and the decimator unmuted at 150 ms (tx-macro's work items). The level and the 175.5 Hz in it
 *                  go to the log every half second. Everything is undone in reverse, the mic biases off before the codec's reset.
 *   mic=4          the same, up only while Darwin has /dev/hakios-mic open (the HAL plug-in's "Codec" input)
 *   mic_input=N    the microphone (this codec only): 1 AMIC1 (ADC1, MIC BIAS1, SMIC ADC0: Android's main microphone, the default),
 *                  3 AMIC3 (ADC2 with "ADC2 MUX" INP3, MIC BIAS3, SMIC ADC2, the codec's port 1 on the master's port 3: which of the
 *                  phone's microphones each is is not known), 0 AMIC1's path with the decimator on ZERO (exact silence: the floor)
 *   mic_dec=N      the TX macro's decimator (0..7, default 0); it is bit N of the port's channel mask
 *   mic_port=N     the codec DMA port: 3 TX_CDC_DMA_TX_3 (0xb037, tx_macro_tx1, the default), 4 TX_CDC_DMA_TX_4 (0xb039, tx_macro_tx2)
 *   mic_gain=N     the ADC's analog gain, "ADC1 Volume" or "ADC2 Volume" (0..20, default 6; 0.25 dB a step in wcd937x.c's TLV)
 *   mic_vol=N      the TX macro's digital volume of the decimator, TX_VOL_CTL ("TX_DECn Volume"), in dB (0..40, default 20; 0 is 0 dB,
 *                  what the phone's register held). See mic_sm7150.h for where the 20 comes from
 *   mic_lax=1      a register of the codec or the master that does not read back what was written is said and gone on from, not
 *                  a stop (for a first run, where which bits read back is not known)
 *   mic_frame=0    (the WCD937x) the frame left at 50 x 2 and no bank switch: the port written into the bank in use and the other (the
 *                  master's hstop 1, no half-rate command). A test of whether the codec survives the bank switch, not a way to record
 *                  (Android's ports need the 16 columns). The default, 1, is Android's: 50 x 16 and the switch.
 *   mic_div2=0     (the WCD937x) the half-rate command to all devices (SCP_HOST_CLK_DIV2_CTL, which swrm_apply_port_config() gives) left out
 *   mic_test=4     (the WCD937x) the codec's SCP_FRAME_CTRL_BANK0/1 (0x60, 0x70) read back after the bank switch (Android never reads them)
 *   mic_tap=1      with haptic=5: the vibration motor from 2 s to 3 s of listening; the log says whether its 175.5 Hz was in the
 *                  samples (listening is at least 5 s then)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <kern/kalloc.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>

#include "kernel.h"
#include "one_reader.h"
#include "cache.h"
#include "board.h"
#include "time.h"
#include "mic_sm7150.h"

static LCK_GRP_DECLARE(mic_lock_group, "hakios-mic");
static LCK_MTX_DECLARE(mic_lock, &mic_lock_group);      /* what is asked for, and given back */

static uint32_t level;
static bool running;

/*
 * A WCD937x on an SM7150 (the Mi 9T), not a WCD938x on the board file's numbers: set once, by hakios_mic_dsp_up(), when
 * the board is the one mic_sm7150.h is for. The board file has no lpass { } or mic { } for it yet, so its blocks, pins and
 * reset are mic_sm7150.h's, and what is different in the bring-up is told where it is (every `wcd937x' below).
 */
static bool wcd937x;
static uint32_t mic_vreg;               /* boot-arg mic_vreg=1: the codec's supply L10A raised to 1.8 V before its reset is released */
static uint32_t mic_slew = 1;           /* boot-arg mic_slew=0: bolero's two SoundWire slew registers left alone */
static uint32_t mic_lax;                /* boot-arg mic_lax=1 (the WCD937x): a write that does not read back is said, not a stop */
static uint32_t mic_dec = 0;            /* boot-arg mic_dec=N (the WCD937x): the TX macro's decimator, 0..7 */
static uint32_t mic_portn = 3;          /* boot-arg mic_port=N (the WCD937x): 3 TX_CDC_DMA_TX_3 (0xb037), 4 TX_CDC_DMA_TX_4 (0xb039) */
static uint32_t mic_gain = MIC937_GAIN_DEFAULT;  /* boot-arg mic_gain=N (the WCD937x): the ADC's analog gain */
static uint32_t mic_vol = MIC937_VOL_DEFAULT;   /* boot-arg mic_vol=N (the WCD937x): the decimator's digital volume (TX_VOL_CTL), dB */

static int say(const char *format, ...) __printflike(1, 2);

/*
 * Every line is kept as well, and all of them said again at the run's end (hakios_mic_quiesce()):
 * the log of a run keeps its beginning and its end, and this happens in between.
 */
#define KEPT_LINES              400
static char kept[KEPT_LINES][168];
static unsigned kept_count;

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	strlcpy(kept[kept_count++ % KEPT_LINES], line, sizeof(kept[0]));
	return length;
}

/* A line that says all went as it should: not said again in Darwin's later recordings (mic=4), where it is the same each time. */
static bool quiet;
#define note(...)       do { if (!quiet) { say(__VA_ARGS__); } } while (0)

void
hakios_mic_quiesce(void)
{
	if (kept_count == 0) {
		return;
	}
	for (const char *c = "mic: what happened in this run, again:\n"; *c != 0; c++) {
		loader_log_putc(*c);
	}
	for (unsigned i = kept_count > KEPT_LINES ? kept_count - KEPT_LINES : 0; i < kept_count; i++) {
		loader_log_putc('>');
		loader_log_putc(' ');
		const char *line = kept[i % KEPT_LINES];
		size_t length = strlen(line);

		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		if (length == 0 || line[length - 1] != '\n') {
			loader_log_putc('\n');
		}
	}
}

#define HAKIOS_MMIO_EXACT
#include "mmio.h"

static bool broken;                     /* a write that did not read back: nothing more is written, all is undone */
static char last_write[120] = "nothing written";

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
	note("mic: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

/*
 * A register written (and read back, unless `check' is 0: some bits clear themselves). A write that
 * does not read back as written (in the bits of `check') stops the bring-up.
 */
static bool
put(struct block *b, const char *name, uint32_t offset, uint32_t value, uint32_t check)
{
	uint32_t back;

	if (broken) {
		return false;
	}
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	snprintf(last_write, sizeof(last_write), "%#x to %s %s (%#x)", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
	back = rd(b->base + offset);
	if ((back & check) != (value & check)) {
		if (mic_lax) {
			say("mic: %s %s (%#x) <- %#x, but it reads %#x: going on (mic_lax=1)\n", b->name, name, b->phys + offset, value, back);
			return true;
		}
		say("mic: %s %s (%#x) <- %#x, but it reads %#x: STOPPING HERE\n", b->name, name, b->phys + offset, value, back);
		broken = true;
		return false;
	}
	note("mic: %s %s (%#x) <- %#x%s\n", b->name, name, b->phys + offset, value, check ? ", reads back" : "");
	return true;
}

/* only the bits of `mask' changed */
static bool
put_bits(struct block *b, const char *name, uint32_t offset, uint32_t mask, uint32_t value)
{
	uint32_t now;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	now = rd(b->base + offset);
	return put(b, name, offset, (now & ~mask) | (value & mask), mask);
}

/* ---- the DSP: votes and clocks ------------------------------------------------------------------- */

#define APR_SVC_AFE                             4
#define APR_BASIC_RSP_RESULT                    0x000110e8u
#define APR_WAIT_MS                             1000
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST       0x000100f4u
#define AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST   0x000100f5u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST     0x000100f6u
#define LPASS_HW_MACRO_BLOCK                    3
#define LPASS_HW_DCODEC_BLOCK                   4
#define CLOCK_TX_CORE                           0x30c
#define CLOCK_TX_NPL                            0x30d
#define CLOCK_HZ                                19200000
#define CLOCK_COUPLE_NO                         1

static bool unanswered;                 /* the last command() had no answer (the DSP may have done it all the same) */

/*
 * The DSP did not answer a request whose answer carries the handle it is given back with (a vote, our
 * memory's map, a device path): if it was done, it cannot be undone. Nothing more is asked of the DSP
 * for the microphone until the run ends, so that no more of it is left held.
 */
static bool dsp_held;

static void
held(const char *what)
{
	say("mic: %s: NO ANSWER; if the DSP did it, it cannot be given back without the answer's handle: the microphone "
	    "stays off until the run ends\n", what);
	dsp_held = true;
	broken = true;
}

static bool
command(const char *what, uint8_t service, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	unanswered = !hakios_adsp_apr(service, 0, 0, opcode, payload, length, APR_WAIT_MS, answer);
	if (unanswered) {
		say("mic: %s (opcode %#x): NO ANSWER\n", what, opcode);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		if (answer->words[1] == 0) {
			note("mic: %s: done\n", what);
		} else {
			say("mic: %s: REFUSED: %s\n", what, hakios_apr_status_name(answer->words[1]));
		}
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("mic: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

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
	return command(what, APR_SVC_AFE, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool
afe_clock(const char *what, uint32_t id, bool on)
{
	struct afe_clock_set clock = { 1, id, CLOCK_HZ, CLOCK_COUPLE_NO, 0, on };

	return afe_service_param(what, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

static uint32_t vote_handle[5];
static bool voted[5], core_clock, npl_clock;

static bool
vote(uint32_t block, const char *client)
{
	struct {
		uint32_t block;
		char client[8];
	} __attribute__((packed)) request = { block, { 0 } };
	struct hakios_apr_answer answer;
	char what[80];

	strlcpy(request.client, client, sizeof(request.client));
	snprintf(what, sizeof(what), "the LPASS's vote for block %u (\"%s\")", block, client);
	if (!command(what, APR_SVC_AFE, AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &request, sizeof(request),
	    AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &answer)) {
		if (unanswered) {
			held(what);
		}
		return false;
	}
	vote_handle[block] = answer.words[0];
	voted[block] = true;
	say("mic: %s: given, handle %u\n", what, vote_handle[block]);
	return true;
}

static void
devote(uint32_t block)
{
	uint32_t request[2] = { block, vote_handle[block] };
	char what[64];

	if (!voted[block]) {
		return;
	}
	snprintf(what, sizeof(what), "the LPASS's vote for block %u, given back", block);
	(void)command(what, APR_SVC_AFE, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST, request, sizeof(request), 0, NULL);
	voted[block] = false;
}

static bool
clocks_on(void)
{
	/* (an SM7150 has the one vote, "lpass_core_hw_vote", block 3: no block 4 in its tree, and the DSP is not asked for one) */
	if (!vote(LPASS_HW_MACRO_BLOCK, "LPASS_HW_MACRO") || (!wcd937x && !vote(LPASS_HW_DCODEC_BLOCK, "LPASS_HW_DCODEC"))) {
		return false;
	}
	/*
	 * Each clock taken before it is asked for: one the DSP did not answer for may be on all the same,
	 * and is turned off with the rest (an off for one that is not on is refused, and no harm)
	 */
	core_clock = true;
	if (!afe_clock("the TX macro's core clock (0x30c) at 19.2 MHz, on", CLOCK_TX_CORE, true)) {
		return false;
	}
	npl_clock = true;
	return afe_clock("the TX macro's NPL clock (0x30d) at 19.2 MHz, on", CLOCK_TX_NPL, true);
}

static void
clocks_off(void)
{
	if (npl_clock) {
		(void)afe_clock("the TX macro's NPL clock, off", CLOCK_TX_NPL, false);
		npl_clock = false;
	}
	if (core_clock) {
		(void)afe_clock("the TX macro's core clock, off", CLOCK_TX_CORE, false);
		core_clock = false;
	}
	devote(LPASS_HW_DCODEC_BLOCK);
	devote(LPASS_HW_MACRO_BLOCK);
}

/* ---- the blocks, read ------------------------------------------------------------------------------ */

/* (where each is: the SoC file's lpass { }, at the start) */
static struct block tx_macro = { "the TX macro", 0, 0x1000 };
static struct block va_macro = { "the VA macro", 0, 0x1000 };
static struct block tx_swr = { "the TX SoundWire master", 0, 0x2000 };
static struct block tx_hctl = { "the TX SoundWire master's HCTL", 0, 0x1000 };        /* the page of its register ... */
#define HCTL                    (hakios_board()->lpass.tx_swr_hctl & 0xfffu)            /* ... and where in it that is */
static struct block lpi = { "the LPASS pins", 0, 0x10000 };
static struct block tlmm = { "the pin controller", 0, 0x100000 };       /* where: the SoC file's pins { }, at the start */

/* the TX SoundWire's pins (the SoC file's lpass { } swr-tx-pins): the clock without a pull, the data lines pulled down */
#define SWR_PINS                (wcd937x ? MIC937_PIN_COUNT : (unsigned)hakios_board()->lpass.swr_tx_pin_count)
#define SWR_PIN(i)              (wcd937x ? (unsigned)mic937_swr_pins[i].gpio : (unsigned)hakios_board()->lpass.swr_tx_pins[i])
#define SWR_SLEW_BIT(i)         ((unsigned)hakios_board()->lpass.swr_tx_slew[i])
#define SWR_PULL(i)             ((i) == 0 ? 0u : 2u)

/* The codec's reset: which of the SoC's pins it is on is the board's mic { } (the codec node's reset-gpios). */
#define RESET_PIN               ((uint32_t)hakios_board()->mic.codec_reset)
#define TLMM_CFG_RESET          hakios_tlmm_offset(hakios_board(), RESET_PIN)
#define TLMM_IO_RESET           (hakios_tlmm_offset(hakios_board(), RESET_PIN) + 4)

/* "gpio83 " and what is said of it (for one line at a time: the text is the last asked for) */
static const char *
reset_name(const char *what)
{
	static char name[64];

	snprintf(name, sizeof(name), "gpio%u %s", RESET_PIN, what);
	return name;
}

static struct block lpi_slew = { "the LPASS pins' slew rates", 0, 0x1000 };     /* where: the SoC file's lpass { } */

/*
 * mic=1 on the Mi 9T: what is read is the TX macro (its core clock is on), the SoundWire pins and the reset pin of the
 * LPASS's pin block (read under the one vote the Mi 9T's pin driver names), and bolero's two slew registers. Not read: the VA
 * macro (its own clock, 0x30b, is not asked for), and the TX SoundWire master (it needs the macro's SoundWire clock, which is
 * written, and nothing is written at this level). Each block's first read is said before it is made, so that a log that stops
 * says which one stopped it.
 */
static void
look_937x(void)
{
	static const struct { const char *name; uint32_t offset; } tx[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "SWR_CONTROL", 0x008 }, { "TOP_CFG0", 0x080 },
		{ "SWR_CTRL", 0x088 }, { "FREQ_MCLK", 0x090 }, { "SWR_AMIC0_CTL", 0x0d0 }, { "SWR_AMIC1_CTL", 0x0d4 },
	};
	char name[64];

	say("mic: next: the TX macro's registers (%#x)\n", MIC937_TX_MACRO);
	for (size_t i = 0; i < sizeof(tx) / sizeof(tx[0]); i++) {
		(void)get(&tx_macro, tx[i].name, tx[i].offset);
	}
	say("mic: next: the LPASS pins (%#x): gpio%u, %u, %u (SoundWire TX) and gpio%u (the codec's reset)\n", MIC937_LPI,
	    SWR_PIN(0), SWR_PIN(1), SWR_PIN(2), MIC937_RESET_GPIO);
	for (unsigned i = 0; i < SWR_PINS; i++) {
		snprintf(name, sizeof(name), "gpio%u config (SoundWire TX)", SWR_PIN(i));
		(void)get(&lpi, name, mic937_lpi_offset(SWR_PIN(i)));
		snprintf(name, sizeof(name), "gpio%u in/out", SWR_PIN(i));
		(void)get(&lpi, name, mic937_lpi_offset(SWR_PIN(i)) + 4);
	}
	(void)get(&lpi, "gpio24 config (the codec's reset)", mic937_lpi_offset(MIC937_RESET_GPIO));
	(void)get(&lpi, "gpio24 in/out", mic937_lpi_offset(MIC937_RESET_GPIO) + 4);
	if (mic_slew) {
		say("mic: next: bolero's slew registers (%#x, %#x)\n", MIC937_SLEW_REG1, MIC937_SLEW_REG2);
		(void)get(&lpi_slew, "slew register 1", 0);
		(void)get(&lpi_slew, "slew register 2", 4);
	}
	say("mic: the look is done: all the blocks read without a fault\n");
}

static void
look(void)
{
	static const struct { const char *name; uint32_t offset; } tx[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "SWR_CONTROL", 0x008 }, { "TOP_CFG0", 0x080 },
		{ "SWR_CTRL", 0x088 }, { "FREQ_MCLK", 0x090 }, { "SWR_AMIC0_CTL", 0x0d0 }, { "SWR_AMIC1_CTL", 0x0d4 },
	}, va[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "TOP_CFG0", 0x080 },
	}, swr[] = {
		{ "COMP_HW_VERSION", 0x000 }, { "COMP_CFG", 0x004 }, { "COMP_STATUS", 0x014 }, { "COMP_PARAMS", 0x100 },
		{ "COMP_MASTER_ID", 0x104 }, { "INTERRUPT_STATUS", 0x200 }, { "ENUMERATOR_CFG", 0x500 },
		{ "ENUMERATOR_STATUS", 0x504 }, { "MCP_FRAME_CTRL_BANK0", 0x101c }, { "MCP_BUS_CTRL", 0x1044 },
		{ "MCP_CFG", 0x1048 }, { "MCP_STATUS", 0x104c }, { "MCP_SLV_STATUS", 0x1090 },
	};
	if (wcd937x) {
		look_937x();
		return;
	}
	for (size_t i = 0; i < sizeof(tx) / sizeof(tx[0]); i++) {
		(void)get(&tx_macro, tx[i].name, tx[i].offset);
	}
	for (size_t i = 0; i < sizeof(va) / sizeof(va[0]); i++) {
		(void)get(&va_macro, va[i].name, va[i].offset);
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		char name[48];

		snprintf(name, sizeof(name), "gpio%u config (SoundWire TX)", SWR_PIN(i));
		(void)get(&lpi, name, 0x1000 * SWR_PIN(i));
		snprintf(name, sizeof(name), "gpio%u in/out", SWR_PIN(i));
		(void)get(&lpi, name, 0x1000 * SWR_PIN(i) + 4);
	}
	(void)get(&tlmm, reset_name("config (the codec's reset)"), TLMM_CFG_RESET);
	(void)get(&tlmm, reset_name("in/out"), TLMM_IO_RESET);
	/* (last: the master is a block of its own, and not yet known; with its version above 1.5.1 the votes are all it needs) */
	for (size_t i = 0; i < sizeof(swr) / sizeof(swr[0]); i++) {
		(void)get(&tx_swr, swr[i].name, swr[i].offset);
	}
	(void)get(&tx_hctl, "HCTL", HCTL);
}

/* ---- the codec's reset, the master's pins ------------------------------------------------------------ */

static uint32_t found_reset_cfg, found_reset_io;
static bool reset_taken;

static void
lpi_map(void)
{
	if (lpi.base == 0) {
		lpi.base = ml_io_map(lpi.phys, lpi.size);
	}
}

/*
 * The WCD937x's reset on the Mi 9T is a pin of the LPASS's own block (LPI gpio24), not of the main pin controller:
 * msm-cdc-pinctrl's two states, "sleep" (function 2, 16 mA, no pull, output low) and "active" (the same, high), 20 us
 * between them. What the pin held is kept (found_reset_cfg, _io) and put back by reset_restore().
 */
static bool
reset_release_lpi(void)
{
	const uint32_t cfg_at = mic937_lpi_offset(MIC937_RESET_GPIO), io_at = cfg_at + 4;
	uint32_t low = mic937_lpi_cfg(0, MIC937_RESET_FUNCTION, MIC937_RESET_MA, LPI_PULL_NONE, true, 0);
	uint32_t high = mic937_lpi_cfg(0, MIC937_RESET_FUNCTION, MIC937_RESET_MA, LPI_PULL_NONE, true, 1);

	say("mic: next: the codec's reset (LPI gpio%u: %#x)\n", MIC937_RESET_GPIO, MIC937_LPI + cfg_at);
	lpi_map();
	found_reset_cfg = rd(lpi.base + cfg_at);
	found_reset_io = rd(lpi.base + io_at);
	reset_taken = true;
	say("mic: the codec's reset (LPI gpio%u) found: config %#x, in/out %#x (%s)\n", MIC937_RESET_GPIO, found_reset_cfg,
	    found_reset_io, found_reset_io & LPI_DIR_OUTPUT ? found_reset_cfg & LPI_CFG_LEVEL ? "an output, high" : "an output, low" :
	    "an input");
	low = (found_reset_cfg & ~LPI_CFG_MASK) | low;
	high = (found_reset_cfg & ~LPI_CFG_MASK) | high;
	/* the level goes in before the pin turns into an output, as lpi_config_set() writes them: no glitch to high */
	if (!put(&lpi, "gpio24 config: function 2, 16 mA, no pull, level low (the codec's reset)", cfg_at, low, LPI_CFG_MASK) ||
	    !put(&lpi, "gpio24 in/out: output", io_at, LPI_DIR_OUTPUT, LPI_DIR_OUTPUT)) {
		return false;
	}
	spin_us(30);
	if (!put(&lpi, "gpio24 config: level high (the codec out of reset)", cfg_at, high, LPI_CFG_MASK)) {
		return false;
	}
	spin_us(30);
	return true;
}

static bool
reset_release(void)
{
	if (wcd937x) {
		return reset_release_lpi();
	}
	if (tlmm.base == 0) {
		tlmm.base = ml_io_map(tlmm.phys, tlmm.size);
	}
	found_reset_cfg = rd(tlmm.base + TLMM_CFG_RESET);
	found_reset_io = rd(tlmm.base + TLMM_IO_RESET);
	reset_taken = true;
	/* the sleep state: gpio, 16 mA, no pull, output low; 20 us; the active state: output high */
	if (!put(&tlmm, reset_name("out (the codec's reset)"), TLMM_IO_RESET, 0, 2) ||
	    !put(&tlmm, reset_name("config: gpio, 16 mA, no pull, output"), TLMM_CFG_RESET, 0x3c0, 0x3ff)) {
		return false;
	}
	spin_us(30);
	if (!put(&tlmm, reset_name("out: high (the codec out of reset)"), TLMM_IO_RESET, 2, 2)) {
		return false;
	}
	spin_us(30);
	return true;
}

static void
reset_restore(void)
{
	if (!reset_taken) {
		return;
	}
	broken = false;         /* (putting back is done whatever went before) */
	if (wcd937x) {
		const uint32_t cfg_at = mic937_lpi_offset(MIC937_RESET_GPIO), io_at = cfg_at + 4;

		/* the codec back in reset (level low, still an output), then the pin as it was found: its level first, then its direction */
		(void)put(&lpi, "gpio24 config: level low (the codec in reset)", cfg_at, found_reset_cfg & ~LPI_CFG_LEVEL, LPI_CFG_LEVEL);
		(void)put(&lpi, "gpio24 config, as it was found", cfg_at, found_reset_cfg, LPI_CFG_MASK);
		(void)put(&lpi, "gpio24 in/out, as it was found", io_at, found_reset_io, LPI_DIR_OUTPUT);
		reset_taken = false;
		return;
	}
	(void)put(&tlmm, reset_name("out: low (the codec in reset)"), TLMM_IO_RESET, 0, 2);
	(void)put(&tlmm, reset_name("config, as it was found"), TLMM_CFG_RESET, found_reset_cfg, 0x3ff);
	(void)put(&tlmm, reset_name("out, as it was found"), TLMM_IO_RESET, found_reset_io & 2, 2);
	reset_taken = false;
}

static uint32_t found_pin_cfg[4], found_pin_dir[4], found_slew, found_slew2, slew_mask;   /* (the slew bits the pins have) */
static bool pins_taken;

/* where each block is: the SoC file's pins { } and lpass { } */
static void
blocks_from_board(void)
{
	if (wcd937x) {
		/* (the board file has no lpass { } for this phone yet: mic_sm7150.h's) */
		tx_macro.phys = MIC937_TX_MACRO;
		va_macro.phys = MIC937_VA_MACRO;
		tx_swr.phys = MIC937_TX_SWR;
		tx_hctl.phys = 0;               /* (no qcom,swrm-hctl-reg: no gating) */
		lpi.phys = MIC937_LPI;
		/* (its 32 pins at 0x1000 each, pinctrl-lpi.c's LPI_ADDRESS_SIZE: gpio18-24 are past the first 64 KB) */
		lpi.size = MIC937_LPI_SIZE;
		lpi_slew.phys = MIC937_SLEW_REG1 & ~0xfffu;
		return;
	}
	tlmm.phys = hakios_board()->pins.tlmm;
	tlmm.size = hakios_tlmm_span(hakios_board());
	tx_macro.phys = hakios_board()->lpass.tx_macro;
	va_macro.phys = hakios_board()->lpass.va_macro;
	tx_swr.phys = hakios_board()->lpass.tx_swr;
	tx_hctl.phys = hakios_board()->lpass.tx_swr_hctl & ~0xfffu;
	lpi.phys = hakios_board()->lpass.lpi;
	lpi_slew.phys = hakios_board()->lpass.lpi_slew;
}

/*
 * The Mi 9T's SoundWire pins, as the "active" states of tx_swr_clk, tx_swr_data1 and tx_swr_data2 have them (function,
 * 8 mA, bus hold; not outputs), after bolero's two slew registers: its probe writes both once, 0x3333 and 0xf, and does not
 * read them. Both are read first and put back as found. If they do not read back what is written that is said and not
 * held against the rest (check mask 0): they are written, as Android writes them, not looked at.
 */
static bool
pins_on_937x(void)
{
	say("mic: next: the SoundWire TX pins%s\n", mic_slew ? " and bolero's slew registers" : " (mic_slew=0: the slew registers left alone)");
	lpi_map();
	if (mic_slew && lpi_slew.base == 0) {
		lpi_slew.base = ml_io_map(lpi_slew.phys, lpi_slew.size);
	}
	for (unsigned i = 0; i < MIC937_PIN_COUNT; i++) {
		found_pin_cfg[i] = rd(lpi.base + mic937_lpi_offset(mic937_swr_pins[i].gpio));
		found_pin_dir[i] = rd(lpi.base + mic937_lpi_offset(mic937_swr_pins[i].gpio) + 4);
	}
	pins_taken = true;
	say("mic: the SoundWire TX pins found: gpio%u %#x/%#x, gpio%u %#x/%#x, gpio%u %#x/%#x (config/in-out)\n", mic937_swr_pins[0].gpio,
	    found_pin_cfg[0], found_pin_dir[0], mic937_swr_pins[1].gpio, found_pin_cfg[1], found_pin_dir[1],
	    mic937_swr_pins[2].gpio, found_pin_cfg[2], found_pin_dir[2]);
	if (mic_slew) {
		found_slew = rd(lpi_slew.base + (MIC937_SLEW_REG1 & 0xfff));
		found_slew2 = rd(lpi_slew.base + (MIC937_SLEW_REG2 & 0xfff));
		slew_mask = 0xffffffffu;
		say("mic: bolero's slew registers found: %#x, %#x; now %#x, %#x\n", found_slew, found_slew2, MIC937_SLEW_VAL1,
		    MIC937_SLEW_VAL2);
		if (!put(&lpi_slew, "slew register 1", MIC937_SLEW_REG1 & 0xfff, MIC937_SLEW_VAL1, 0) ||
		    !put(&lpi_slew, "slew register 2", MIC937_SLEW_REG2 & 0xfff, MIC937_SLEW_VAL2, 0)) {
			return false;
		}
	}
	for (unsigned i = 0; i < MIC937_PIN_COUNT; i++) {
		const struct mic937_pin *pin = &mic937_swr_pins[i];
		uint32_t cfg = mic937_lpi_cfg(found_pin_cfg[i], pin->function, pin->drive_ma, pin->pull, false, 0);
		char what[64];

		snprintf(what, sizeof(what), "gpio%u config: function %u, %u mA, bus hold (SoundWire TX)", pin->gpio, pin->function,
		    pin->drive_ma);
		if (!put(&lpi, what, mic937_lpi_offset(pin->gpio), cfg, LPI_CFG_MASK) ||
		    !put(&lpi, "its direction: in", mic937_lpi_offset(pin->gpio) + 4, 0, LPI_DIR_OUTPUT)) {
			return false;
		}
	}
	return true;
}

static bool
pins_on(void)
{
	uint32_t slew;

	if (wcd937x) {
		return pins_on_937x();
	}
	if (lpi.base == 0) {
		lpi.base = ml_io_map(lpi.phys, lpi.size);
	}
	if (lpi_slew.base == 0) {
		lpi_slew.base = ml_io_map(lpi_slew.phys, lpi_slew.size);
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		found_pin_cfg[i] = rd(lpi.base + 0x1000 * SWR_PIN(i));
		found_pin_dir[i] = rd(lpi.base + 0x1000 * SWR_PIN(i) + 4);
	}
	found_slew = rd(lpi_slew.base);
	pins_taken = true;
	slew = found_slew;
	for (unsigned i = 0; i < SWR_PINS; i++) {
		slew = (slew & ~(3u << SWR_SLEW_BIT(i))) | (1u << SWR_SLEW_BIT(i));
		slew_mask |= 3u << SWR_SLEW_BIT(i);
	}
	if (!put(&lpi_slew, "slew rates: 1 for the SoundWire's pins", 0, slew, slew_mask)) {
		return false;
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		/* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output: function 1, 2 mA, not an output */
		uint32_t cfg = (found_pin_cfg[i] & ~0x3ffu) | SWR_PULL(i) | 1u << 2;

		if (!put(&lpi, i == 0 ? "the SoundWire TX clock's pin" : "a SoundWire TX data pin", 0x1000 * SWR_PIN(i), cfg, 0x3ff) ||
		    !put(&lpi, "its direction: in", 0x1000 * SWR_PIN(i) + 4, 0, 2)) {
			return false;
		}
	}
	return true;
}

static void
pins_restore(void)
{
	if (!pins_taken) {
		return;
	}
	broken = false;
	for (unsigned i = 0; i < SWR_PINS; i++) {
		(void)put(&lpi, "a pin, as it was found", 0x1000 * SWR_PIN(i), found_pin_cfg[i], 0x3ff);
		(void)put(&lpi, "its direction, as it was found", 0x1000 * SWR_PIN(i) + 4, found_pin_dir[i], 2);
	}
	if (wcd937x) {
		if (mic_slew) {
			(void)put(&lpi_slew, "slew register 1, as it was found", MIC937_SLEW_REG1 & 0xfff, found_slew, 0);
			(void)put(&lpi_slew, "slew register 2, as it was found", MIC937_SLEW_REG2 & 0xfff, found_slew2, 0);
		}
		pins_taken = false;
		return;
	}
	(void)put(&lpi_slew, "slew rates, as they were found", 0, found_slew, slew_mask);
	pins_taken = false;
}

/* ---- the TX macro's clocks, the SoundWire master ----------------------------------------------------- */

#define TX_MCLK_CONTROL         0x000
#define TX_FS_CNT_CONTROL       0x004
#define TX_SWR_CONTROL          0x008
#define TX_FREQ_MCLK            0x090
#define VA_MCLK_CONTROL         0x000
#define VA_FS_CNT_CONTROL       0x004
#define VA_TOP_CFG0             0x080

#define SWRM_COMP_HW_VERSION            0x0000
#define SWRM_COMP_CFG                   0x0004
#define SWRM_COMP_SW_RESET              0x0008
#define SWRM_COMP_STATUS                0x0014
#define SWRM_INTERRUPT_STATUS           0x0200
#define SWRM_INTERRUPT_EN               0x0204
#define SWRM_INTERRUPT_CLEAR            0x0208
/* the interrupt bits swr-mstr-ctrl.c's handler acts on (swrm_registers.h) */
#define SWRM_INT_CLASH                  0x0008
#define SWRM_INT_RD_FIFO_OVERFLOW       0x0010
#define SWRM_INT_RD_FIFO_UNDERFLOW      0x0020
#define SWRM_INT_WR_FIFO_OVERFLOW       0x0040
#define SWRM_INT_CMD_ERROR              0x0080
#define SWRM_INT_CMD_ID_FINISHED        0x0400  /* SPECIAL_CMD_ID_FINISHED: a broadcast (command id 15) is through */
#define SWRM_CPU1_INTERRUPT_EN          0x0210
#define SWRM_CMD_FIFO_WR_CMD            0x0300
#define SWRM_CMD_FIFO_RD_CMD            0x0304
#define SWRM_CMD_FIFO_CMD               0x0308
#define SWRM_CMD_FIFO_STATUS            0x030c
#define SWRM_CMD_FIFO_CFG               0x0314
#define SWRM_CMD_FIFO_RD_FIFO           0x0318
#define SWRM_ENUMERATOR_CFG             0x0500
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_1(m) (0x0530 + 0x8 * (m))
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_2(m) (0x0534 + 0x8 * (m))
#define SWRM_MCP_FRAME_CTRL_BANK0       0x101c
#define SWRM_MCP_STATUS                 0x104c
#define SWRM_MCP_BUS_CTRL               0x1044
#define SWRM_MCP_CFG                    0x1048
#define SWRM_MCP_SLV_STATUS             0x1090
#define SWRM_INTERRUPT_STATUS_MASK      0x1fdfd
#define SWR_BUS_HZ                      9600000         /* MCLK_FREQ: FREQ_MCLK 1 is 9.6 MHz */
#define SWR_ROWS                        50
#define SWR_COLUMNS                     2
#define SWR_FRAME_SYNC_HZ               4000
#define CODEC_TX_ID                     0x000d01170223ull       /* the tree's wcd938x-tx-slave */
#define SWRS_SCP_INT_STATUS_MASK_1      0x41
#define WCD937X_EFUSE_REG_0             0x34b0

static bool tx_clocks_taken, master_taken;
static uint32_t found_hctl;
static uint8_t read_id = 0;

static bool
tx_clocks_on(void)
{
	tx_clocks_taken = true;
	if (wcd937x) {
		say("mic: next: the TX macro's clocks and its SoundWire clock\n");
		/*
		 * The SM6150 family's bolero is the older one: no fs-gen sequence in the VA macro (its VA clock is not asked for at
		 * all). tx_macro_mclk_enable() and tx_macro_swrm_clock() only: the 9.6 MHz clock, the counter, the SoundWire clock
		 * with the first reset.
		 */
		return put(&tx_macro, "FREQ_MCLK: 9.6 MHz (it reads 0 back whatever is written)", TX_FREQ_MCLK, 1, 0) &&
		       put_bits(&tx_macro, "MCLK_CONTROL: on", TX_MCLK_CONTROL, 0x01, 0x01) &&
		       put_bits(&tx_macro, "FS_CNT_CONTROL: on", TX_FS_CNT_CONTROL, 0x01, 0x01) &&
		       put_bits(&tx_macro, "SWR_CONTROL: reset", TX_SWR_CONTROL, 0x02, 0x02) &&
		       put_bits(&tx_macro, "SWR_CONTROL: clock on", TX_SWR_CONTROL, 0x01, 0x01) &&
		       put_bits(&tx_macro, "SWR_CONTROL: reset over", TX_SWR_CONTROL, 0x02, 0x00);
	}
	/* bolero_clk_rsc_fs_gen_request(): the tree's qcom,fs-gen-sequence, register, mask, value */
	return put_bits(&va_macro, "MCLK_CONTROL (fs-gen)", VA_MCLK_CONTROL, 0x01, 0x01) &&
	       put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen)", VA_FS_CNT_CONTROL, 0x03, 0x03) &&
	       put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen)", VA_FS_CNT_CONTROL, 0x03, 0x01) &&
	       put_bits(&va_macro, "TOP_CFG0 (fs-gen)", VA_TOP_CFG0, 0x02, 0x02) &&
	       /*
	        * tx_macro_mclk_enable(): "9.6 MHz MCLK" -- written as Android writes it; on the phone it reads
	        * 0 back whether the macro's clock runs or not (Android never reads it)
	        */
	       put(&tx_macro, "FREQ_MCLK: 9.6 MHz (it reads 0 back whatever is written)", TX_FREQ_MCLK, 1, 0) &&
	       put_bits(&tx_macro, "MCLK_CONTROL: on", TX_MCLK_CONTROL, 0x01, 0x01) &&
	       put_bits(&tx_macro, "FS_CNT_CONTROL: on", TX_FS_CNT_CONTROL, 0x01, 0x01) &&
	       /* tx_macro_tx_va_mclk_enable(): the SoundWire clock, with the first reset */
	       put_bits(&tx_macro, "SWR_CONTROL: reset", TX_SWR_CONTROL, 0x02, 0x02) &&
	       put_bits(&tx_macro, "SWR_CONTROL: clock on", TX_SWR_CONTROL, 0x01, 0x01) &&
	       put_bits(&tx_macro, "SWR_CONTROL: reset over", TX_SWR_CONTROL, 0x02, 0x00);
}

static void
tx_clocks_off(void)
{
	if (!tx_clocks_taken) {
		return;
	}
	broken = false;
	(void)put_bits(&tx_macro, "SWR_CONTROL: clock off", TX_SWR_CONTROL, 0x01, 0x00);
	(void)put_bits(&tx_macro, "FS_CNT_CONTROL: off", TX_FS_CNT_CONTROL, 0x01, 0x00);
	(void)put_bits(&tx_macro, "MCLK_CONTROL: off", TX_MCLK_CONTROL, 0x01, 0x00);
	(void)put(&tx_macro, "FREQ_MCLK: as at reset", TX_FREQ_MCLK, 0, 0);
	if (wcd937x) {
		tx_clocks_taken = false;
		return;
	}
	(void)put_bits(&va_macro, "TOP_CFG0 (fs-gen off)", VA_TOP_CFG0, 0x02, 0x00);
	(void)put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen off)", VA_FS_CNT_CONTROL, 0x03, 0x00);
	(void)put_bits(&va_macro, "MCLK_CONTROL (fs-gen off)", VA_MCLK_CONTROL, 0x01, 0x00);
	tx_clocks_taken = false;
}

static uint32_t
swr_rd(uint32_t offset)
{
	if (tx_swr.base == 0) {
		tx_swr.base = ml_io_map(tx_swr.phys, tx_swr.size);
	}
	return rd(tx_swr.base + offset);
}

static bool
master_on(void)
{
	uint32_t ssp = SWR_BUS_HZ * 2 / (SWR_ROWS * SWR_COLUMNS * SWR_FRAME_SYNC_HZ), cfg;
	bool linked = false;

	master_taken = true;
	if (wcd937x) {
		say("mic: next: the TX SoundWire master (%#x), started\n", MIC937_TX_SWR);
	}
	if (!wcd937x) {
		if (tx_hctl.base == 0) {
			tx_hctl.base = ml_io_map(tx_hctl.phys, tx_hctl.size);
		}
		found_hctl = rd(tx_hctl.base + HCTL);
		/* "SW workaround to gate hw_ctl for SWR version >= 1.6" */
		if (!put(&tx_hctl, "HCTL: bit 1 cleared", HCTL, found_hctl & ~2u, 0x3)) {
			return false;
		}
		spin_us(505);
	}
	/* swrm_runtime_resume(): the reset written twice, as it does */
	if (!put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0) || !put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0) ||
	    !put(&tx_swr, "MCP_BUS_CTRL", SWRM_MCP_BUS_CTRL, 1, 0)) {
		return false;
	}
	/* swrm_master_init() */
	cfg = (swr_rd(SWRM_MCP_CFG) & ~0x3e0000u) | 0x1fu << 17;
	if (!put(&tx_swr, "MCP_FRAME_CTRL_BANK0: 50 rows, 2 columns", SWRM_MCP_FRAME_CTRL_BANK0, 1u << 3 | 0u | (ssp - 1) << 16,
	    0xffffffff) ||
	    !put(&tx_swr, "ENUMERATOR_CFG: auto", SWRM_ENUMERATOR_CFG, 1, 1) ||
	    !put(&tx_swr, "MCP_CFG: 31 pings", SWRM_MCP_CFG, cfg, 0x3e0000) ||
	    !put(&tx_swr, "CMD_FIFO_CFG: 3 retries", SWRM_CMD_FIFO_CFG, 3, 0xff) ||
	    !put(&tx_swr, "MCP_BUS_CTRL", SWRM_MCP_BUS_CTRL, 2, 0) ||
	    !put(&tx_swr, "COMP_CFG: interrupts as pulses", SWRM_COMP_CFG, 2, 0) ||
	    !put(&tx_swr, "INTERRUPT_CLEAR", SWRM_INTERRUPT_CLEAR, 0xffffffff, 0) ||
	    !put(&tx_swr, "INTERRUPT_EN", SWRM_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) ||
	    !put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) ||
	    !put(&tx_swr, "COMP_CFG: on", SWRM_COMP_CFG, 3, 0)) {
		return false;
	}
	for (int i = 0; i < 100 && !linked; i++) {
		linked = swr_rd(SWRM_COMP_STATUS) & 1;
		if (!linked) {
			spin_us(510);
		}
	}
	say("mic: the SoundWire link %s (COMP_STATUS %#x)\n", linked ? "IS UP" : "DID NOT COME UP", swr_rd(SWRM_COMP_STATUS));
	if (!linked) {
		return false;
	}
	return put(&tx_swr, "CMD_FIFO_CFG: | 0x80000000", SWRM_CMD_FIFO_CFG, swr_rd(SWRM_CMD_FIFO_CFG) | 0x80000000u, 0);
}

static void
master_off(void)
{
	if (!master_taken) {
		return;
	}
	broken = false;
	(void)put(&tx_swr, "COMP_CFG: off", SWRM_COMP_CFG, 0, 0);
	(void)put(&tx_swr, "INTERRUPT_EN: none", SWRM_INTERRUPT_EN, 0, 0);
	(void)put(&tx_swr, "CPU1_INTERRUPT_EN: none", SWRM_CPU1_INTERRUPT_EN, 0, 0);
	(void)put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0);
	if (!wcd937x) {
		(void)put(&tx_hctl, "HCTL, as it was found", HCTL, found_hctl, 0x3);
	}
	master_taken = false;
}

/* A command to a device on the bus (SWR_REG_VAL_PACK): a register written. */
static bool
swr_write(uint8_t device, uint16_t reg, uint8_t value, uint8_t id)
{
	uint32_t command = reg | (uint32_t)id << 16 | (uint32_t)device << 20 | (uint32_t)value << 24;

	for (int i = 0; i < 20 && ((swr_rd(SWRM_CMD_FIFO_STATUS) >> 8) & 0x1f) >= 16; i++) {
		spin_us(500);
	}
	snprintf(last_write, sizeof(last_write), "SoundWire: device %u register %#x <- %#x", device, reg, value);
	wr(tx_swr.base + SWRM_CMD_FIFO_WR_CMD, command);
	spin_us(155);
	return true;
}

static uint8_t codec_device;
static uint32_t swr_flushes;            /* the command FIFO flushed (swr_flush()), this run */

/*
 * Interrupts cleared as swr_mstr_interrupt() clears them: the bits written to INTERRUPT_CLEAR, then 0 (so that a clear register that
 * holds what is written does not keep those interrupts from being seen again: SPECIAL_CMD_ID_FINISHED after the next broadcast).
 */
static void
swr_clear(uint32_t bits)
{
	wr(tx_swr.base + SWRM_INTERRUPT_CLEAR, bits);
	wr(tx_swr.base + SWRM_INTERRUPT_CLEAR, 0);
}

/*
 * What swr-mstr-ctrl.c's interrupt handler does for a command error (a read or a write no device answered or took) and for a write
 * FIFO overflow: it flushes the command FIFO (SWRM_CMD_FIFO_CMD <- 1) and clears the interrupts. Until that is done the master does
 * not take the next command: the log of 2026-12-13 00:43 (logs/004355-run.log) shows the FIFO's count of commands rise by one
 * for each command after the first read that had no answer (fifo 0x3600012d, 0x3600022d, 0x3600042d ...), and no read after that
 * one came back, whatever the register. swrm_cmd_fifo_rd_cmd() does the same by itself when a read has failed twice more.
 */
static void
swr_flush(const char *why)
{
	uint32_t status = swr_rd(SWRM_INTERRUPT_STATUS);

	wr(tx_swr.base + SWRM_CMD_FIFO_CMD, 1);
	swr_clear(status & SWRM_INTERRUPT_STATUS_MASK);
	swr_flushes++;
	say("mic: SoundWire: the command FIFO flushed (%s): interrupts %#x, FIFO now %#x\n", why, status, swr_rd(SWRM_CMD_FIFO_STATUS));
}

/*
 * The master's and the bus's state in one line (for the points where the log has to say which of "the bus is down", "the master's FIFO is
 * stuck" and "the device dropped off" it was): the interrupts, the command FIFO, MCP_STATUS (bit 0 the bank in use), the slave status
 * (two bits a device: 1 attached, 0 not on the bus), the frame of each bank; then the master's version (COMP_HW_VERSION) and
 * CMD_FIFO_CFG: its bit 31 ("continue execute on command ignore", master_on()) is what the 4.0 tree sets only from version 1.5.1
 * (0x01050001) on. On an older master a read nobody answers may stop the FIFO until it is flushed, which is what 004355 looked like.
 */
static void
swr_state(const char *when)
{
	uint32_t slaves = swr_rd(SWRM_MCP_SLV_STATUS);

	say("mic: SoundWire (%s): interrupts %#x, FIFO %#x, MCP_STATUS %#x (bank %u), slaves %#x (device %u: %u), frames %#x %#x; "
	    "version %#x, CMD_FIFO_CFG %#x\n", when, swr_rd(SWRM_INTERRUPT_STATUS), swr_rd(SWRM_CMD_FIFO_STATUS), swr_rd(SWRM_MCP_STATUS),
	    swr_rd(SWRM_MCP_STATUS) & 1, slaves, codec_device, (slaves >> (2 * codec_device)) & 3, swr_rd(SWRM_MCP_FRAME_CTRL_BANK0),
	    swr_rd(SWRM_MCP_FRAME_CTRL_BANK0 + 0x40), swr_rd(SWRM_COMP_HW_VERSION), swr_rd(SWRM_CMD_FIFO_CFG));
}

/*
 * ... and one read: false if the answer does not come (or is not this command's). Read ids run 1..14: with 0 in the run, a read whose
 * command was not taken found the empty read FIFO's 0 and took it for the answer to id 0 (the log's 0x132 "read" of 0).
 * swrm_cmd_fifo_rd_cmd()'s retries: 500 us apart, and at the last one the FIFO flushed and the command given again.
 */
static bool
swr_read(uint8_t device, uint16_t reg, uint8_t *value)
{
	uint32_t answer = 0;
	const uint32_t command = reg | (uint32_t)device << 20 | 1u << 24;

	read_id = read_id < 14 ? read_id + 1 : 1;
	wr(tx_swr.base + SWRM_CMD_FIFO_RD_CMD, command | (uint32_t)read_id << 16);
	spin_us(255);
	for (int tries = 0; tries < 4; tries++) {
		for (int i = 0; i < 20 && ((swr_rd(SWRM_CMD_FIFO_STATUS) >> 16) & 0x1f) == 0; i++) {
			spin_us(500);
		}
		answer = swr_rd(SWRM_CMD_FIFO_RD_FIFO);
		if (((answer >> 8) & 0xf) == read_id) {
			*value = (uint8_t)answer;
			return true;
		}
		spin_us(505);
		if (tries == 2) {
			swr_flush("a read not answered");
			wr(tx_swr.base + SWRM_CMD_FIFO_RD_CMD, command | (uint32_t)read_id << 16);
			spin_us(255);
		}
	}
	say("mic: SoundWire: device %u register %#x: no answer (fifo %#x, last %#x, interrupts %#x)\n", device, reg, swr_rd(SWRM_CMD_FIFO_STATUS),
	    answer, swr_rd(SWRM_INTERRUPT_STATUS));
	swr_flush("after a read with no answer");
	return false;
}

/* the codec's TX device, enumerated: its device number, 0 if it did not show up */
static uint8_t
codec_wait(void)
{
	for (int waited = 0; waited < 200; waited++) {
		for (uint8_t d = 1; d <= 11; d++) {
			uint64_t id = (uint64_t)swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d)) << 32 | swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));
			uint32_t status = (swr_rd(SWRM_MCP_SLV_STATUS) >> (2 * d)) & 3;

			if ((wcd937x ? mic937_tx_id_is_ours(id) : (id & 0xffffffffffffull) == CODEC_TX_ID) && (status == 1 || status == 2)) {
				say("mic: the codec's TX device is device %u on the bus (ID %#llx, status %u) after %d ms\n", d,
				    id & 0xffffffffffffull, status, waited);
				return d;
			}
		}
		sleep_ms(1);
	}
	say("mic: the codec's TX device did not show up; the master has seen:\n");
	for (uint8_t d = 1; d <= 11; d++) {
		uint64_t id = (uint64_t)swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d)) << 32 | swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));

		if (id != 0) {
			say("mic:   device %u: ID %#llx\n", d, id);
		}
	}
	say("mic:   slave status %#x\n", swr_rd(SWRM_MCP_SLV_STATUS));
	return 0;
}

static void
codec_look(void)
{
	static const struct { const char *name; uint16_t reg; } regs[] = {
		{ "DIGITAL_CHIP_ID0", 0x3401 }, { "DIGITAL_CHIP_ID1", 0x3402 }, { "DIGITAL_CHIP_ID2", 0x3403 },
		{ "DIGITAL_CHIP_ID3", 0x3404 }, { "SCP DEVICE_ID_0", 0x0050 }, { "SCP DEVICE_ID_1", 0x0051 },
	};

	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint8_t value;

		if (swr_read(codec_device, regs[i].reg, &value)) {
			say("mic: the codec's %s (%#x) = %#x\n", regs[i].name, regs[i].reg, value);
		}
	}
	if (wcd937x) {
		/* DIGITAL_EFUSE_REG_0's bits [4:1] say which of the family it is (read only) */
		uint8_t efuse;

		if (swr_read(codec_device, WCD937X_EFUSE_REG_0, &efuse)) {
			say("mic: the codec's DIGITAL_EFUSE_REG_0 (%#x) = %#x: %s\n", WCD937X_EFUSE_REG_0, efuse, mic937_variant_name(efuse));
		}
	}
}

/* ---- mic=3: the codec set up as Android sets it up for the main microphone ----------------------------- */

#define WCD_ANA_BIAS                    0x3001
#define WCD_ANA_TX_CH1                  0x300e
#define WCD_ANA_TX_CH2                  0x300f
#define WCD_ANA_TX_CH3                  0x3010          /* (the WCD937x's, with TX_CH3_HPF, TX_NEW_TX_CH2_SEL, HPH_OCP_CTL, RX_OCP_CTL) */
#define WCD_ANA_TX_CH3_HPF              0x3011
#define WCD_TX_NEW_TX_CH2_SEL           0x3127
#define WCD_HPH_OCP_CTL                 0x30ce
#define WCD_RX_OCP_CTL                  0x30b6
#define WCD_ANA_MICB1                   0x3022
#define WCD_ANA_MICB2                   0x3023
#define WCD_ANA_MICB3                   0x3025
#define WCD_ANA_MICB4                   0x3026
#define WCD_BIAS_VBG_FINE_ADJ           0x3029
#define WCD_MICB1_TEST_CTL_1            0x306b
#define WCD_MICB1_TEST_CTL_2            0x306c
#define WCD_MICB2_TEST_CTL_1            0x306e
#define WCD_MICB2_TEST_CTL_2            0x306f
#define WCD_MICB3_TEST_CTL_1            0x3071
#define WCD_MICB3_TEST_CTL_2            0x3072
#define WCD_MICB4_TEST_CTL_1            0x3074
#define WCD_MICB4_TEST_CTL_2            0x3075
#define WCD_TX_3_4_TEST_BLK_EN2         0x308f
#define WCD_HPH_REFBUFF_UHQA_CTL        0x30dd
#define WCD_HPH_SURGE_HPHLR_SURGE_EN    0x30e2
#define WCD_SLEEP_CTL                   0x3103
#define WCD_LDORXTX_CONFIG              0x312a
#define WCD_HPH_NEW_INT_RDAC_GAIN_CTL   0x3132
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_L  0x3140
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_R  0x3141
#define WCD_TXFE_ICTRL_STG2MAIN_ULP     0x31df
#define WCD_TXFE_ICTRL_STG2CASC_ULP     0x31e1
#define WCD_SWR_TX_CLK_RATE             0x3405
#define WCD_CDC_ANA_CLK_CTL             0x3408
#define WCD_CDC_DIG_CLK_CTL             0x3409
#define WCD_CDC_TX_ANA_MODE_0_1         0x3410
#define WCD_CDC_ANA_TX_CLK_CTL          0x3417
#define WCD_CDC_REQ_CTL                 0x3457
#define WCD_CDC_DMIC_CTL                0x345b
#define WCD_INTR_LEVEL_0                0x3474
#define WCD_EFUSE_REG_30                0x34ce
#define WCD_TX_REQ_FB_CTL_0             0x34d0
#define SWRS_SCP_CONTROL                0x0044
#define SWRS_SCP_FRAME_CTRL_BANK(m)     (0x0060 + 0x10 * (m))
#define SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(m) (0x00e0 + 0x10 * (m))
#define SWRS_DP_CHANNEL_ENABLE_BANK(n, m) (0x120 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_SAMPLE_CONTROL_1_BANK(n, m) (0x122 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_SAMPLE_CONTROL_2_BANK(n, m) (0x123 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_OFFSET_CONTROL_1_BANK(n, m) (0x124 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_OFFSET_CONTROL_2_BANK(n, m) (0x125 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_LANE_CONTROL_BANK(n, m) (0x128 + 0x100 * (n) + 0x10 * (m))
#define SWRM_MCP_FRAME_CTRL_BANK(m)     (0x101c + 0x40 * (m))
#define SWRM_DP_PORT_CTRL_BANK(n, m)    (0x1024 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_PORT_CTRL_2_BANK(n, m)  (0x1028 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_PORT_HCTRL_BANK(n, m)   (0x1034 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_SAMPLECTRL2_BANK(n, m)  (0x103c + 0x100 * (n) + 0x40 * (m))

static uint8_t write_id;

/* a register of the codec's (device codec_device on the bus) written and, unless `check' is 0, read back */
static bool
codec_put(uint16_t reg, uint8_t value, uint8_t check)
{
	uint8_t back = 0;

	if (broken) {
		return false;
	}
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, reg, value, write_id);
	if (check == 0) {
		note("mic: the codec's 0x%04x <- 0x%02x\n", reg, value);
		return true;
	}
	if (!swr_read(codec_device, reg, &back)) {
		say("mic: the codec's 0x%04x <- 0x%02x, but it reads 0x%02x: STOPPING HERE\n", reg, value, back);
		broken = true;
		return false;
	}
	if ((back & check) != (value & check)) {
		if (mic_lax) {
			say("mic: the codec's 0x%04x <- 0x%02x, but it reads 0x%02x: going on (mic_lax=1)\n", reg, value, back);
			return true;
		}
		say("mic: the codec's 0x%04x <- 0x%02x, but it reads 0x%02x: STOPPING HERE\n", reg, value, back);
		broken = true;
		return false;
	}
	note("mic: the codec's 0x%04x <- 0x%02x, reads back\n", reg, value);
	return true;
}

static bool
codec_bits(uint16_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now = 0;

	if (broken || !swr_read(codec_device, reg, &now)) {
		broken = true;
		return false;
	}
	return (now & mask) == (value & mask) || codec_put(reg, (uint8_t)((now & ~mask) | (value & mask)), mask);
}

/* a command to all devices on the bus (device 15, command id 15: Android's broadcasts) */
static void
broadcast(uint16_t reg, uint8_t value)
{
	uint32_t status;
	int waited;

	swr_clear(SWRM_INT_CMD_ID_FINISHED);
	swr_write(0xf, reg, value, 0xf);
	/*
	 * swrm_cmd_fifo_wr_cmd(): 10 ms for the broadcast to complete on the MSM variant of the master, on the others a wait of up to 200 ms
	 * for the interrupt that says it is through (SPECIAL_CMD_ID_FINISHED, which swrm_irq_handler() turns into complete(&broadcast)).
	 * Both here: the interrupt looked for (said, to show the master took the command), and 10 ms at least.
	 */
	for (waited = 0; waited < 100 && !((status = swr_rd(SWRM_INTERRUPT_STATUS)) & SWRM_INT_CMD_ID_FINISHED); waited++) {
		sleep_ms(1);
	}
	status = swr_rd(SWRM_INTERRUPT_STATUS);
	swr_clear(status & SWRM_INT_CMD_ID_FINISHED);
	if (waited < 10) {
		sleep_ms(10 - waited);
	}
	note("mic: SoundWire, to all: 0x%04x <- 0x%02x (%s after %d ms; interrupts %#x)\n", reg, value,
	    (status & SWRM_INT_CMD_ID_FINISHED) ? "finished" : "NOT FINISHED", waited, status);
	if (status & (SWRM_INT_CMD_ERROR | SWRM_INT_WR_FIFO_OVERFLOW)) {
		swr_flush("a command error after a broadcast");
	}
}

/* to all devices, with an ordinary command id (swrm_cmd_fifo_wr_cmd(..., 0xF, 0x00, ...)) */
static void
to_all(uint16_t reg, uint8_t value)
{
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(0xf, reg, value, write_id);
	note("mic: SoundWire, to all: 0x%04x <- 0x%02x\n", reg, value);
}

/* wcd938x_bind(), wcd938x_set_micbias_data(), wcd938x_init_reg() */
static bool
codec_init(void)
{
	uint8_t efuse = 0;
	/* the tree's qcom,cdc-micbias1..4-mv: 2750 mV, (2750 - 1000) / 50 */
	const uint8_t vout = (2750 - 1000) / 50;

	if (!codec_put(WCD_INTR_LEVEL_0, 0, 0xff) || !codec_put(WCD_INTR_LEVEL_0 + 1, 0, 0xff) ||
	    !codec_put(WCD_INTR_LEVEL_0 + 2, 0, 0xff) ||
	    !codec_bits(WCD_ANA_MICB1, 0x3f, vout) || !codec_bits(WCD_ANA_MICB2, 0x3f, vout) ||
	    !codec_bits(WCD_ANA_MICB3, 0x3f, vout) || !codec_bits(WCD_ANA_MICB4, 0x3f, vout) ||
	    !codec_bits(WCD_SLEEP_CTL, 0x0e, 0x0e) || !codec_bits(WCD_SLEEP_CTL, 0x80, 0x80)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_SLEEP_CTL, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_LDORXTX_CONFIG, 0x10, 0x00) || !codec_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0x80) ||
	    !codec_bits(WCD_ANA_BIAS, 0x80, 0x80) || !codec_bits(WCD_ANA_BIAS, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(10);
	if (!codec_bits(WCD_ANA_BIAS, 0x40, 0x00) || !codec_bits(WCD_HPH_NEW_INT_RDAC_GAIN_CTL, 0xf0, 0x00) ||
	    !codec_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x1f, 0x15) || !codec_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_R, 0x1f, 0x15) ||
	    !codec_bits(WCD_HPH_REFBUFF_UHQA_CTL, 0xc0, 0x80) || !codec_bits(WCD_CDC_DMIC_CTL, 0x02, 0x02) ||
	    !codec_bits(WCD_TXFE_ICTRL_STG2CASC_ULP, 0xff, 0x14) || !codec_bits(WCD_TXFE_ICTRL_STG2MAIN_ULP, 0x1f, 0x08) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0, 0xff, 0x55) || !codec_bits(WCD_TX_REQ_FB_CTL_0 + 1, 0xff, 0x44) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0 + 2, 0xff, 0x11) || !codec_bits(WCD_TX_REQ_FB_CTL_0 + 3, 0xff, 0x00) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0 + 4, 0xff, 0x00) ||
	    !codec_bits(WCD_MICB1_TEST_CTL_1, 0xe0, 0xe0) || !codec_bits(WCD_MICB2_TEST_CTL_1, 0xe0, 0xe0) ||
	    !codec_bits(WCD_MICB3_TEST_CTL_1, 0xe0, 0xe0) || !codec_bits(WCD_MICB4_TEST_CTL_1, 0xe0, 0xe0) ||
	    !codec_bits(WCD_TX_3_4_TEST_BLK_EN2, 0x01, 0x00) || !swr_read(codec_device, WCD_EFUSE_REG_30, &efuse) ||
	    !codec_bits(WCD_SLEEP_CTL, 0x0e, (uint8_t)((efuse & 0x07) << 1)) ||
	    !codec_bits(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xc0, 0x00)) {
		return false;
	}
	say("mic: the codec is set up as wcd938x_init_reg() sets it up (efuse 30: %#x)\n", efuse);
	return true;
}

/*
 * The bus and ADC1's data port as Android has them while the phone records from its handset
 * microphones (the HAL's "handset-mic" = "handset-dmic-endfire": ADC1, the main microphone, and
 * ADC4, the top one, both in "low power" mode). With two ADCs on, wcd938x_codec_enable_adc() asks
 * for twice an ADC's 4.8 MHz, 9.6 MHz, and swr-mstr-ctrl adds its ports' rates up to the same: the
 * bus at 9.6 MHz (MCLK / 1), the frame 50 rows x 16 columns, the codec's TX clock rate "9.6 MHz".
 * The ports then come from the 9.6 MHz tables: the codec's (the tree's qcom,swr-phy-dev-addr makes
 * swrm_get_device_frame_shape() use swrdev_frame_params_9p6MHz: tx_wcd_9p6MHz TX1 { si 3, offsets
 * 0 0, lane 1 }) and the master's (sm_port_map_shima, usecase 0: tx_frame_params_shima TX1 { si 7,
 * offsets 0 0, lane 1 }). ADC1 alone is all that is on here; its port is the codec's port 0 (its
 * DP1), channel 1, to the master's port 1, channel 1. Written into the bank not in use, then the
 * banks switched, then the other bank.
 *
 * Android's tables for ADC1 alone (the "main-mic" path: a 4.8 MHz bus, si 7 on both sides) carry
 * half of what ADC1 makes in "low power" mode: what comes out of the decimator is then a loud,
 * clipped tone at about the bus clock / 560, whatever the microphone hears (mic_main=1 shows it).
 */
static uint8_t bank_now;
static uint32_t adc_on = 1;             /* boot-arg mic_adc=0 (a test): ADC1 and its mic bias left off, the port alone */
static uint32_t main_timing;            /* boot-arg mic_main=1 (a test): the bus and ports of Android's one-microphone tables */
static uint32_t tap;                    /* boot-arg mic_tap=1 (a test): the vibration motor (haptic=5) runs from 2 s to 3 s of listening */
static uint32_t test_bits;              /* boot-arg mic_test=N (tests): 1 no mic bias, 2 the ADC's input held (HPF init), 4 SCP_FRAME_CTRL read back */
static uint32_t mic_div2 = 1;           /* boot-arg mic_div2=0 (the WCD937x): no half-rate command (SCP_HOST_CLK_DIV2_CTL) before the frame; 1 is Android's */
static uint32_t mic_frame = 1;          /* boot-arg mic_frame=N (the WCD937x): 1 the frame 50 x 16 and the bank switch (Android's), 0 neither */
static uint32_t port_hctrl = 0xf0;      /* the master port's DP_PORT_HCTRL: hstop 15, hstart 0 (Android's); hstop 1 for mic_frame=0 */

static bool
port_config(uint8_t bank, bool first)
{
	uint8_t codec_interval = main_timing ? 7 : 3, master_interval = 7;

	/* the codec's side (swrm_apply_port_config() first: the devices' clock halved in that bank) */
	if (first) {
		to_all(SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank), 0x01);
	}
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_CHANNEL_ENABLE_BANK(0, bank), 0x01, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_SAMPLE_CONTROL_1_BANK(0, bank), codec_interval, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_SAMPLE_CONTROL_2_BANK(0, bank), 0, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_OFFSET_CONTROL_1_BANK(0, bank), 0, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_OFFSET_CONTROL_2_BANK(0, bank), 0, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_LANE_CONTROL_BANK(0, bank), 1, write_id);
	note("mic: the codec's data port 1, bank %u: channel 1 on, sample interval %u, offsets 0 0, lane 1\n", bank, codec_interval);
	/* the master's port 1 */
	return put(&tx_swr, "DP_PORT_CTRL (port 1): channel 1, offsets 0 0, interval 7", SWRM_DP_PORT_CTRL_BANK(1, bank),
	           0x01u << 24 | 0u << 16 | 0u << 8 | master_interval, 0xffffffff) &&
	       put(&tx_swr, "DP_SAMPLECTRL2 (port 1)", SWRM_DP_SAMPLECTRL2_BANK(1, bank), 0, 0xff) &&
	       put(&tx_swr, "DP_PORT_CTRL_2 (port 1): lane 1", SWRM_DP_PORT_CTRL_2_BANK(1, bank), 1, 0xff) &&
	       /* (it reads 0 back on the phone whatever is written; Android writes it and never reads it) */
	       put(&tx_swr, "DP_PORT_HCTRL (port 1): hstop 15, hstart 0", SWRM_DP_PORT_HCTRL_BANK(1, bank), 0xf0, 0);
}

static bool
datapath_on(void)
{
	/* the codec's TX clock rate: "9.6 MHz" (0) in both banks; "4.8 MHz" (1) for mic_main=1 */
	uint8_t current = 0, bank, rate = main_timing ? 1 : 0;
	uint32_t frame;

	/* wcd938x_codec_enable_adc(): the codec's TX clock rate in the bank about to be used */
	if (!swr_read(codec_device, SWRS_SCP_CONTROL, &current)) {
		return false;
	}
	bank = (current & 0x40) ? 0 : 1;
	if (!codec_bits(WCD_SWR_TX_CLK_RATE, bank ? 0xf0 : 0x0f, (uint8_t)(bank ? rate << 4 : rate))) {
		return false;
	}
	/* swrm_slvdev_datapath_control() */
	bank = (swr_rd(SWRM_MCP_STATUS) & 1) ? 0 : 1;
	if (!put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) || !port_config(bank, true)) {
		return false;
	}
	/*
	 * 50 rows, 16 columns; the bus at 9.6 MHz: MCLK / 1, "ssp period" 9.6 MHz x 2 / (50 x 16 x 4000) = 6
	 * (mic_main=1: 4.8 MHz, MCLK / 2, 3)
	 */
	frame = (swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank)) & ~0xff07ffu) | 1u << 3 | 7u | (main_timing ? 1u : 0u) << 8 |
	    (main_timing ? 3u - 1 : 6u - 1) << 16;
	if (!put(&tx_swr, main_timing ? "MCP_FRAME_CTRL (the bank to come): 50 x 16, MCLK / 2" :
	    "MCP_FRAME_CTRL (the bank to come): 50 x 16, MCLK / 1", SWRM_MCP_FRAME_CTRL_BANK(bank), frame, 0xff07ff)) {
		return false;
	}
	broadcast(SWRS_SCP_FRAME_CTRL_BANK(bank), 1u << 3 | 7u);       /* (enable_bank_switch(): the switch itself) */
	bank_now = (swr_rd(SWRM_MCP_STATUS) & 1);
	say("mic: the banks switched: the master is in bank %u now (asked for %u)\n", bank_now, bank);
	if (bank_now != bank || !port_config(bank ? 0 : 1, false)) {
		return false;
	}
	/* and the codec's rate in the other bank */
	if (!codec_bits(WCD_SWR_TX_CLK_RATE, bank ? 0x0f : 0xf0, (uint8_t)(bank ? rate : rate << 4))) {
		return false;
	}
	/* (what the codec's port says it is set to, both banks; its interrupts) */
	for (uint8_t b = 0; b < 2; b++) {
		uint8_t v[6] = { 0 };

		(void)swr_read(codec_device, SWRS_DP_CHANNEL_ENABLE_BANK(0, b), &v[0]);
		(void)swr_read(codec_device, SWRS_DP_SAMPLE_CONTROL_1_BANK(0, b), &v[1]);
		(void)swr_read(codec_device, SWRS_DP_OFFSET_CONTROL_1_BANK(0, b), &v[2]);
		(void)swr_read(codec_device, SWRS_DP_LANE_CONTROL_BANK(0, b), &v[3]);
		(void)swr_read(codec_device, SWRS_SCP_FRAME_CTRL_BANK(b), &v[4]);
		(void)swr_read(codec_device, SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(b), &v[5]);
		note("mic: the codec's DP1, bank %u: channels %#x, interval %u, offset %u, lane %u; frame %#x, div2 %#x\n", b, v[0], v[1],
		    v[2], v[3], v[4], v[5]);
	}
	{
		uint8_t status = 0, control = 0, dp_int = 0, dp_ctl = 0;

		(void)swr_read(codec_device, 0x0040, &status);
		(void)swr_read(codec_device, SWRS_SCP_CONTROL, &control);
		(void)swr_read(codec_device, 0x0100, &dp_int);
		(void)swr_read(codec_device, 0x0102, &dp_ctl);
		note("mic: the codec's SCP int status %#x, control/status %#x; DP1 int status %#x, port control %#x; the master's DP1 "
		    "interrupt status %#x\n", status, control, dp_int, dp_ctl, swr_rd(0x1100));
	}
	return true;
}

/* "MIC BIAS1" (wcd938x_micbias_control(MICB_ENABLE)), then ADC1's request (wcd938x_enable_req()) in "low power" mode */
static bool
adc1_on(void)
{
	return codec_bits(WCD_CDC_DIG_CLK_CTL, 0xf0, 0xf0) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) &&
	       codec_bits(WCD_CDC_ANA_TX_CLK_CTL, 0x01, 0x01) && codec_bits(WCD_MICB1_TEST_CTL_2, 0x01, 0x01) &&
	       codec_bits(WCD_MICB2_TEST_CTL_2, 0x01, 0x01) && codec_bits(WCD_MICB3_TEST_CTL_2, 0x01, 0x01) &&
	       codec_bits(WCD_MICB4_TEST_CTL_2, 0x01, 0x01) && codec_bits(WCD_ANA_MICB1, 0xc0, (test_bits & 1) ? 0x00 : 0x40) &&
	       /* "ADC1 Volume" 6 (Xiaomi's mixer paths) */
	       codec_bits(WCD_ANA_TX_CH1, 0x1f, 6) &&
	       codec_bits(WCD_CDC_ANA_CLK_CTL, 0x08, 0x08) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) &&
	       codec_bits(WCD_CDC_REQ_CTL, 0x02, 0x02) && codec_bits(WCD_CDC_REQ_CTL, 0x01, 0x00) &&
	       codec_bits(WCD_ANA_TX_CH2, 0x40, 0x40) && codec_bits(WCD_CDC_TX_ANA_MODE_0_1, 0x0f, 0x05) &&
	       codec_bits(WCD_CDC_DIG_CLK_CTL, 0x10, 0x10) && codec_bits(WCD_ANA_TX_CH2, 0x40, (test_bits & 2) ? 0x40 : 0x00);
}

/* ---- the TX macro's decimator 1 ------------------------------------------------------------------------- */

#define TX_TOP_CSR_SWR_CTRL             0x088
#define TX_SWR_MIC0_CTL                 0x0d0
#define TX_SWR_MIC1_CTL                 0x0d4
#define TX_SWR_MIC2_CTL                 0x0c0
#define TX_ADC_MUX1_CFG0                0x108
#define TX_ADC_MUX1_CFG1                0x10c
#define TX1_PATH_CTL                    0x480
#define TX1_PATH_CFG0                   0x484
#define TX1_VOL_CTL                     0x48c
#define TX1_PATH_SEC2                   0x498

#define VA_CORE_ID_0                    0x0c0
#define VA_CORE_ID_1                    0x0c4
#define VA_SWR_MIC_CTL0                 0x0d0
#define VA_SWR_MIC_CTL1                 0x0d4
#define VA_SWR_MIC_CTL2                 0x0d8

static uint32_t smic_input = 1;         /* boot-arg mic_input=N: TX SMIC MUX1's input (1 SWR_MIC0, Android's; 0 ZERO, a test) */
static bool dec_taken, va_mic_taken;
static unsigned bolero_version;         /* 20 or 21: the digital codec's own core ID (bolero_soc_codec_probe()) */
static uint8_t hpf_cut_off;             /* the decimator's high-pass filter as it was found */

/*
 * (CFG0 and SEC2 among them: a recording that ends before the filter has settled leaves it at 150 Hz,
 * which the next would otherwise find and keep as the decimator's own)
 */
static const uint32_t dec_regs[] = {
	TX_TOP_CSR_SWR_CTRL, TX_SWR_MIC0_CTL, TX_SWR_MIC1_CTL, TX_SWR_MIC2_CTL, TX_SWR_MIC2_CTL + 4, TX_SWR_MIC2_CTL + 8,
	TX_SWR_MIC2_CTL + 12, TX_ADC_MUX1_CFG0, TX_ADC_MUX1_CFG1, TX1_PATH_CFG0, TX1_PATH_SEC2, TX1_PATH_CTL,
};
static uint32_t found_dec[sizeof(dec_regs) / sizeof(dec_regs[0])], found_va_mic[3];

/*
 * Which bolero this is: its core ID, as bolero_soc_codec_probe() reads it (01 0F: 2.0, 02 0E: 2.1),
 * whatever the tree says ("qcom,bolero-version" 4). 2.1 has the SoundWire mics' clock dividers in
 * the VA macro, which va_macro_init() sets (SWR_MIC_CTL0..2: 0xEE, 0xCC); 2.0 in the TX macro,
 * which tx_macro_enable_dec() sets.
 */
static bool
bolero_look(void)
{
	uint32_t id0 = get(&va_macro, "CORE_ID_0", VA_CORE_ID_0) & 0xff, id1 = get(&va_macro, "CORE_ID_1", VA_CORE_ID_1) & 0xff;

	bolero_version = id0 == 0x01 && id1 == 0x0f ? 20 : id0 == 0x02 && id1 == 0x0e ? 21 : 0;
	say("mic: the digital codec is bolero %s\n", bolero_version == 20 ? "2.0" : bolero_version == 21 ? "2.1" : "OF AN UNKNOWN VERSION");
	if (bolero_version != 21) {
		return bolero_version == 20;
	}
	for (unsigned i = 0; i < 3; i++) {
		found_va_mic[i] = get(&va_macro, "SWR_MIC_CTL (as found)", VA_SWR_MIC_CTL0 + 4 * i);
	}
	va_mic_taken = true;
	return put_bits(&va_macro, "SWR_MIC_CTL0 (va_macro_init())", VA_SWR_MIC_CTL0, 0xee, 0xcc) &&
	       put_bits(&va_macro, "SWR_MIC_CTL1", VA_SWR_MIC_CTL1, 0xee, 0xcc) &&
	       put_bits(&va_macro, "SWR_MIC_CTL2", VA_SWR_MIC_CTL2, 0xee, 0xcc);
}

/* the mixer controls' writes ("TX SMIC MUX1" SWR_MIC0, "TX DEC1 MUX" SWR_MIC), hw_params' rate, and the decimator's PMU */
static bool
dec1_on(void)
{
	uint32_t cfg0;

	for (size_t i = 0; i < sizeof(dec_regs) / sizeof(dec_regs[0]); i++) {
		found_dec[i] = get(&tx_macro, "(as found)", dec_regs[i]);
	}
	dec_taken = true;
	if (!put_bits(&tx_macro, "TX1_TX_PATH_CFG0: an analog mic", TX1_PATH_CFG0, 0x80, 0x00) ||
	    !put_bits(&tx_macro, smic_input == 1 ? "ADC_MUX1_CFG0: SWR_MIC0" : "ADC_MUX1_CFG0: ANOTHER INPUT (mic_input)", TX_ADC_MUX1_CFG0,
	    0x0f, smic_input & 0x0f) ||
	    !put_bits(&tx_macro, "ADC_MUX1_CFG1: SWR_MIC", TX_ADC_MUX1_CFG1, 0x03, 0x01) ||
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: 48 kHz", TX1_PATH_CTL, 0x0f, 0x04) ||
	    /* PRE_PMU: the decimator's mode (0), its PGA muted */
	    !put_bits(&tx_macro, "TX1_TX_PATH_CFG0: mode 0", TX1_PATH_CFG0, 0x06, 0x00) ||
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: muted", TX1_PATH_CTL, 0x10, 0x10) ||
	    /* POST_PMU: on; the high-pass filter at 150 Hz while it settles */
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: on", TX1_PATH_CTL, 0x20, 0x20)) {
		return false;
	}
	cfg0 = get(&tx_macro, "TX1_TX_PATH_CFG0", TX1_PATH_CFG0);
	hpf_cut_off = (cfg0 & 0x60) >> 5;
	if (hpf_cut_off != 2 && !put_bits(&tx_macro, "TX1_TX_PATH_CFG0: high-pass 150 Hz", TX1_PATH_CFG0, 0x60, 2u << 5)) {
		return false;
	}
	if (hpf_cut_off != 2) {
		if (!put_bits(&tx_macro, "TX1_TX_PATH_SEC2: filter gate", TX1_PATH_SEC2, 0x03, 0x02)) {
			return false;
		}
		sleep_ms(6);
		if (!put_bits(&tx_macro, "TX1_TX_PATH_SEC2", TX1_PATH_SEC2, 0x02, 0x00)) {
			return false;
		}
	}
	/* the gain, written again after the decimator is on ("TX_DEC1 Volume" 84: 0 dB) */
	if (!put(&tx_macro, "TX1_TX_VOL_CTL: 0 dB", TX1_VOL_CTL, get(&tx_macro, "TX1_TX_VOL_CTL", TX1_VOL_CTL), 0xff)) {
		return false;
	}
	if (bolero_version != 20) {
		return true;
	}
	/* bolero 2.0 only: the SoundWire mics' clocks */
	return put_bits(&tx_macro, "TOP_CSR_SWR_CTRL", TX_TOP_CSR_SWR_CTRL, 0x01, 0x01) &&
	       put_bits(&tx_macro, "SWR_MIC0_CTL", TX_SWR_MIC0_CTL, 0x0e, 0x0c) &&
	       put_bits(&tx_macro, "SWR_MIC1_CTL", TX_SWR_MIC1_CTL, 0x0e, 0x0c) &&
	       put_bits(&tx_macro, "SWR_MIC2_CTL", TX_SWR_MIC2_CTL, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC3_CTL", TX_SWR_MIC2_CTL + 4, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC4_CTL", TX_SWR_MIC2_CTL + 8, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC5_CTL", TX_SWR_MIC2_CTL + 12, 0x0e, 0x00);
}

/* after TX_MACRO_AMIC_UNMUTE_DELAY_MS: the PGA unmuted */
static bool
dec1_unmute(void)
{
	return put_bits(&tx_macro, "TX1_TX_PATH_CTL: unmuted", TX1_PATH_CTL, 0x10, 0x00);
}

/* after TX_MACRO_AMIC_HPF_DELAY_MS: the codec's hold on ADC1 let go, the filter back to where it was */
static bool
dec1_settled(void)
{
	return codec_bits(WCD_ANA_TX_CH2, 0x40, (test_bits & 2) ? 0x40 : 0x00) &&
	       put_bits(&tx_macro, "TX1_TX_PATH_CFG0: high-pass as it was", TX1_PATH_CFG0, 0x60, (uint32_t)hpf_cut_off << 5) &&
	       put_bits(&tx_macro, "TX1_TX_PATH_SEC2: filter gate", TX1_PATH_SEC2, 0x03, 0x02) &&
	       (spin_us(21), put_bits(&tx_macro, "TX1_TX_PATH_SEC2", TX1_PATH_SEC2, 0x03, 0x01));
}

static void
dec1_off(void)
{
	if (!dec_taken) {
		return;
	}
	broken = false;
	(void)put_bits(&tx_macro, "TX1_TX_PATH_CTL: muted", TX1_PATH_CTL, 0x10, 0x10);
	(void)put_bits(&tx_macro, "TX1_TX_PATH_CTL: off", TX1_PATH_CTL, 0x20, 0x00);
	for (size_t i = 0; i < sizeof(dec_regs) / sizeof(dec_regs[0]); i++) {
		(void)put(&tx_macro, "(put back as found)", dec_regs[i], found_dec[i], 0);
	}
	dec_taken = false;
}

static void
va_mic_off(void)
{
	if (!va_mic_taken) {
		return;
	}
	broken = false;
	for (unsigned i = 0; i < 3; i++) {
		(void)put(&va_macro, "SWR_MIC_CTL (put back as found)", VA_SWR_MIC_CTL0 + 4 * i, found_va_mic[i], 0);
	}
	va_mic_taken = false;
}

/* ---- mic=3 and mic=4 on the WCD937x: the codec, the decimator, the SoundWire port --------------------------------- */

/*
 * What follows is what Android's drivers do for "handset-mic" on this phone (wcd937x.c, tx-macro.c, swr-mstr-ctrl.c of the
 * vendor's sm6150 tree; the register values are theirs, in their order). Each is a function of its own so that a host test can
 * run one at a time, and each says what it has touched (a flag set before the first write), so that undo() puts back what a
 * run that stopped half way had begun. A write that does not read back stops it all (mic_lax=1: it is said, and it goes on).
 */
static struct mic937_route route = { 1, 1, 1, 1, 0, 2 };        /* mic_input's way: AMIC1, ADC1, MIC BIAS1, port 0, master port 2 */
static bool bias_touched, adc_touched, ports_touched, dec937_taken, dec937_settled, vol937_taken;
static uint8_t hpf937_found;                    /* the decimator's high-pass cut-off as it was found (0: 4 Hz, 1: 75 Hz, 2: 150 Hz) */
static uint32_t found_dec937[5];
static uint32_t found_vol937;                   /* TX_VOL_CTL as found (put back at the end) */

static void
codec_w(uint16_t reg, uint8_t value)
{
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, reg, value, write_id);
}

static uint16_t
micb_reg(unsigned n)
{
	return n == 1 ? WCD_ANA_MICB1 : n == 2 ? WCD_ANA_MICB2 : WCD_ANA_MICB3;
}

/* wcd937x_bind() (its interrupts as edges, wcd937x_set_micbias_data()) and wcd937x_init_reg(), in that order */
static bool
codec_init_937x(void)
{
	const uint8_t micb13 = (uint8_t)mic937_micb_field(MIC937_MICB_MV), micb2 = (uint8_t)mic937_micb_field(MIC937_MICB2_MV);

	if (!codec_put(WCD_INTR_LEVEL_0, 0, 0xff) || !codec_put(WCD_INTR_LEVEL_0 + 1, 0, 0xff) ||
	    !codec_put(WCD_INTR_LEVEL_0 + 2, 0, 0xff) ||
	    !codec_bits(WCD_ANA_MICB1, 0x3f, micb13) || !codec_bits(WCD_ANA_MICB2, 0x3f, micb2) ||
	    !codec_bits(WCD_ANA_MICB3, 0x3f, micb13)) {
		return false;
	}
	if (!codec_bits(WCD_SLEEP_CTL, 0x0e, 0x0e) || !codec_bits(WCD_SLEEP_CTL, 0x80, 0x80)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_SLEEP_CTL, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_LDORXTX_CONFIG, 0x10, 0x00) || !codec_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0x80) ||
	    !codec_bits(WCD_ANA_BIAS, 0x80, 0x80) || !codec_bits(WCD_ANA_BIAS, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(10);
	if (!codec_bits(WCD_ANA_BIAS, 0x40, 0x00) || !codec_bits(WCD_HPH_OCP_CTL, 0xff, 0x3a) ||
	    !codec_bits(WCD_RX_OCP_CTL, 0x0f, 0x02) || !codec_bits(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xff, 0xd9) ||
	    !codec_bits(WCD_MICB1_TEST_CTL_1, 0xff, 0xfa) || !codec_bits(WCD_MICB2_TEST_CTL_1, 0xff, 0xfa) ||
	    !codec_bits(WCD_MICB3_TEST_CTL_1, 0xff, 0xfa)) {
		return false;
	}
	say("mic: the codec is set up as wcd937x_bind() and wcd937x_init_reg() set it up (mic biases 1 and 3 at %u mV, 2 at %u mV)\n",
	    MIC937_MICB_MV, MIC937_MICB2_MV);
	return true;
}

/* "MIC BIASn" powered up: wcd937x_micbias_control(MICB_ENABLE), then its widget's 1 ms (POST_PMU) */
static bool
micbias_937x_on(void)
{
	bias_touched = true;
	if (!codec_bits(WCD_CDC_DIG_CLK_CTL, 0xe0, 0xe0) || !codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) ||
	    !codec_bits(WCD_MICB1_TEST_CTL_2, 0x01, 0x01) || !codec_bits(WCD_MICB2_TEST_CTL_2, 0x01, 0x01) ||
	    !codec_bits(WCD_MICB3_TEST_CTL_2, 0x01, 0x01) ||
	    !codec_bits(micb_reg(route.micbias), 0xc0, (test_bits & 1) ? 0x00 : 0x40)) {
		return false;
	}
	sleep_ms(1);
	say("mic: MIC BIAS%u on (2750 mV)%s\n", route.micbias, (test_bits & 1) ? ": NOT, mic_test=1 leaves it off" : "");
	return true;
}

/*
 * The ADC and its request: the gain (the mixer control "ADC1 Volume" or "ADC2 Volume"; for AMIC3 "ADC2 MUX" INP3),
 * wcd937x_codec_enable_adc() and wcd937x_enable_req(), PRE_PMU of each.
 */
static bool
adc_937x_on(void)
{
	adc_touched = true;
	if (!codec_bits(route.adc == 1 ? WCD_ANA_TX_CH1 : WCD_ANA_TX_CH2, 0x1f, (uint8_t)mic_gain) ||
	    (route.adc == 2 && !codec_bits(WCD_TX_NEW_TX_CH2_SEL, 0x80, 0x80)) ||
	    !codec_bits(WCD_CDC_DIG_CLK_CTL, 0x80, 0x80) || !codec_bits(WCD_CDC_ANA_CLK_CTL, 0x08, 0x08) ||
	    !codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10)) {
		return false;
	}
	if (!codec_bits(WCD_CDC_REQ_CTL, 0x02, 0x02) || !codec_bits(WCD_CDC_REQ_CTL, 0x01, 0x00) ||
	    !codec_bits(WCD_ANA_TX_CH2, 0x40, 0x40) || !codec_bits(WCD_ANA_TX_CH3, 0x40, 0x40) ||
	    !codec_bits(WCD_ANA_TX_CH3_HPF, 0x40, 0x40) || !codec_bits(WCD_CDC_DIG_CLK_CTL, 0x70, 0x70) ||
	    !codec_bits(WCD_ANA_TX_CH1, 0x80, 0x80) || !codec_bits(WCD_ANA_TX_CH2, 0x40, 0x00) ||
	    !codec_bits(WCD_ANA_TX_CH2, 0x80, 0x80) || !codec_bits(WCD_ANA_TX_CH3, 0x80, 0x80) ||
	    !codec_bits(WCD_ANA_TX_CH3_HPF, 0x80, 0x80)) {
		return false;
	}
	/* a test: the ADC's input held (until the hold is let go at 50 ms, which a test that wants it held does not do) */
	if ((test_bits & 2) && !codec_bits(WCD_ANA_TX_CH2, 0x40, 0x40)) {
		return false;
	}
	say("mic: ADC%u on, gain %u, its request on\n", route.adc, mic_gain);
	return true;
}

/* the decimator's registers, in the order they are found and put back */
static uint32_t
dec937_reg(unsigned i)
{
	switch (i) {
	case 0:
		return MIC937_DEC_MUX_CFG0(mic_dec);
	case 1:
		return MIC937_DEC_MUX_CFG1(mic_dec);
	case 2:
		return MIC937_DEC_PATH_CFG0(mic_dec);
	case 3:
		return MIC937_DEC_PATH_SEC2(mic_dec);
	}
	return MIC937_DEC_PATH_CTL(mic_dec);
}

/*
 * The TX macro's decimator: "TX SMIC MUXn" (tx_macro_put_dec_enum(): an analog microphone clears CFG0's bit 7), "TX DECn MUX"
 * SWR_MIC, hw_params' 48 kHz, tx_macro_enable_dec() PRE_PMU (muted) and POST_PMU (on, the gate open, the high-pass at 150 Hz and
 * its gate pulsed if it was not there already, the gain written again).
 */
static bool
dec937_on(void)
{
	const unsigned d = mic_dec;
	uint32_t cfg0;

	for (unsigned i = 0; i < 5; i++) {
		found_dec937[i] = get(&tx_macro, "(as found)", dec937_reg(i));
	}
	dec937_taken = true;
	dec937_settled = false;
	if ((route.smic != 0 && !put_bits(&tx_macro, "TX_PATH_CFG0: an analog mic", MIC937_DEC_PATH_CFG0(d), 0x80, 0x00)) ||
	    !put_bits(&tx_macro, route.smic == 0 ? "ADC_MUX_CFG0: ZERO (mic_input=0)" : "ADC_MUX_CFG0: SMIC ADC", MIC937_DEC_MUX_CFG0(d),
	    0x0f, route.smic) ||
	    !put_bits(&tx_macro, "ADC_MUX_CFG1: SWR_MIC", MIC937_DEC_MUX_CFG1(d), 0x03, 0x01) ||
	    !put_bits(&tx_macro, "TX_PATH_CTL: 48 kHz", MIC937_DEC_PATH_CTL(d), 0x0f, 0x04) ||
	    !put_bits(&tx_macro, "TX_PATH_CTL: muted", MIC937_DEC_PATH_CTL(d), 0x10, 0x10) ||
	    !put_bits(&tx_macro, "TX_PATH_CTL: on", MIC937_DEC_PATH_CTL(d), 0x20, 0x20) ||
	    !put_bits(&tx_macro, "TX_PATH_SEC2: gate open", MIC937_DEC_PATH_SEC2(d), 0x01, 0x00)) {
		return false;
	}
	cfg0 = get(&tx_macro, "TX_PATH_CFG0", MIC937_DEC_PATH_CFG0(d));
	hpf937_found = (uint8_t)((cfg0 & 0x60) >> 5);
	if (hpf937_found != 2) {
		if (!put_bits(&tx_macro, "TX_PATH_CFG0: high-pass 150 Hz", MIC937_DEC_PATH_CFG0(d), 0x60, 2u << 5) ||
		    !put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x02, 0x02)) {
			return false;
		}
		sleep_ms(1);
		if (!put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x02, 0x00)) {
			return false;
		}
	}
	/*
	 * "apply gain after decimator is enabled": tx-macro writes back what the register holds; here it is written with mic_vol dB
	 * (a signed byte, 1 dB a step), not read back as a check: a part that does not keep it is said, and the run goes on at
	 * the volume it has.
	 */
	found_vol937 = get(&tx_macro, "TX_VOL_CTL", MIC937_DEC_VOL_CTL(d));
	vol937_taken = true;
	if (!put(&tx_macro, "TX_VOL_CTL: the digital volume", MIC937_DEC_VOL_CTL(d), mic_vol, 0)) {
		return false;
	}
	{
		uint32_t now_vol = get(&tx_macro, "TX_VOL_CTL", MIC937_DEC_VOL_CTL(d));

		say("mic: TX_VOL_CTL (decimator %u): %u dB asked (found %#x), reads %#x%s\n", d, mic_vol, found_vol937 & 0xff, now_vol & 0xff,
		    (now_vol & 0xff) == mic_vol ? "" : ": NOT WHAT WAS WRITTEN");
	}
	say("mic: decimator %u on, SMIC MUX %s, high-pass found at %s\n", d, route.smic == 0 ? "ZERO" : route.smic == 1 ? "ADC0" : "ADC2",
	    hpf937_found == 0 ? "4 Hz" : hpf937_found == 1 ? "75 Hz" : "150 Hz");
	return true;
}

/*
 * tx_macro_tx_hpf_corner_freq_callback(), 50 ms after the decimator is on: an analog microphone's hold let go
 * (bolero_clear_amic_tx_hold(): ADC0 clears ANA_TX_CH2's bit 6, ADC2 its bit 5), the high-pass back to what it was and its gate pulsed.
 */
static bool
dec937_settled_now(void)
{
	const unsigned d = mic_dec;

	if (!(test_bits & 2) && route.smic == 1 && !codec_bits(WCD_ANA_TX_CH2, 0x40, 0x00)) {
		return false;
	}
	if (!(test_bits & 2) && route.smic == 3 && !codec_bits(WCD_ANA_TX_CH2, 0x20, 0x00)) {
		return false;
	}
	if (hpf937_found != 2) {
		if (!put_bits(&tx_macro, "TX_PATH_CFG0: high-pass as it was", MIC937_DEC_PATH_CFG0(d), 0x60, (uint32_t)hpf937_found << 5) ||
		    !put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x03, 0x02)) {
			return false;
		}
		sleep_ms(1);
		if (!put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x03, 0x01)) {
			return false;
		}
	}
	dec937_settled = true;
	return true;
}

/* tx_macro_mute_update_callback(), 150 ms after the decimator is on: unmuted */
static bool
dec937_unmute(void)
{
	return put_bits(&tx_macro, "TX_PATH_CTL: unmuted", MIC937_DEC_PATH_CTL(mic_dec), 0x10, 0x00);
}

/* PRE_PMD (muted, the filter back if its work had not run) and POST_PMD (off), then what was found put back */
static void
dec937_off(void)
{
	const unsigned d = mic_dec;

	if (!dec937_taken) {
		return;
	}
	broken = false;
	(void)put_bits(&tx_macro, "TX_PATH_CTL: muted", MIC937_DEC_PATH_CTL(d), 0x10, 0x10);
	if (!dec937_settled && hpf937_found != 2) {
		(void)put_bits(&tx_macro, "TX_PATH_CFG0: high-pass as it was", MIC937_DEC_PATH_CFG0(d), 0x60, (uint32_t)hpf937_found << 5);
		(void)put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x02, 0x02);
		sleep_ms(1);
		(void)put_bits(&tx_macro, "TX_PATH_SEC2: filter gate", MIC937_DEC_PATH_SEC2(d), 0x02, 0x00);
	}
	(void)put_bits(&tx_macro, "TX_PATH_CTL: off", MIC937_DEC_PATH_CTL(d), 0x20, 0x00);
	(void)put_bits(&tx_macro, "TX_PATH_CTL: unmuted", MIC937_DEC_PATH_CTL(d), 0x10, 0x00);
	if (vol937_taken) {
		(void)put(&tx_macro, "TX_VOL_CTL: (put back as found)", MIC937_DEC_VOL_CTL(d), found_vol937 & 0xff, 0);
		vol937_taken = false;
	}
	for (unsigned i = 0; i < 5; i++) {
		(void)put(&tx_macro, "(put back as found)", dec937_reg(i), found_dec937[i], 0);
	}
	dec937_taken = false;
}

/*
 * One bank of the port's configuration, as swrm_copy_data_port_config() writes it: the codec's side (channel enable, sample interval,
 * offsets 1 and 2, lane), then the master's (DP_PORT_CTRL: channels << 24 | offset 2 << 16 | offset 1 << 8 | interval; PORT_CTRL_2:
 * the lane; PORT_HCTRL: hstop 15, hstart 0). The first bank's is preceded by swrm_apply_port_config()'s half-rate command to all devices.
 */
static bool
port_config_937x(uint8_t bank, bool first)
{
	const struct mic937_frame f = mic937_frame_for(route.master_port);
	const unsigned n = route.master_port, p = route.codec_port;

	if (first && mic_div2) {
		to_all(SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank), 0x01);
	}
	codec_w(SWRS_DP_CHANNEL_ENABLE_BANK(p, bank), 0x01);
	codec_w(SWRS_DP_SAMPLE_CONTROL_1_BANK(p, bank), f.interval);
	codec_w(SWRS_DP_OFFSET_CONTROL_1_BANK(p, bank), f.offset1);
	codec_w(SWRS_DP_OFFSET_CONTROL_2_BANK(p, bank), f.offset2);
	codec_w(SWRS_DP_LANE_CONTROL_BANK(p, bank), 0);
	note("mic: the codec's data port %u, bank %u: channel 1 on, sample interval %u, offsets %u %u, lane 0\n", p + 1, bank, f.interval,
	    f.offset1, f.offset2);
	return put(&tx_swr, "DP_PORT_CTRL: channel 1, offsets, interval", SWRM_DP_PORT_CTRL_BANK(n, bank),
	           0x01u << 24 | (uint32_t)f.offset2 << 16 | (uint32_t)f.offset1 << 8 | f.interval, 0xffffffff) &&
	       put(&tx_swr, "DP_PORT_CTRL_2: lane 0", SWRM_DP_PORT_CTRL_2_BANK(n, bank), 0, 0xff) &&
	       /* (reads 0 back on the phone whatever is written, as on the other codec; Android writes it and never reads it) */
	       put(&tx_swr, port_hctrl == 0xf0 ? "DP_PORT_HCTRL: hstop 15, hstart 0" : "DP_PORT_HCTRL: hstop 1, hstart 0 (mic_frame=0)",
	           SWRM_DP_PORT_HCTRL_BANK(n, bank), port_hctrl, 0);
}

/* the other half: the port's channel off, in a bank (swrm_disable_ports()) */
static void
port_off_937x(uint8_t bank)
{
	const struct mic937_frame f = mic937_frame_for(route.master_port);

	codec_w(SWRS_DP_CHANNEL_ENABLE_BANK(route.codec_port, bank), 0x00);
	(void)put(&tx_swr, "DP_PORT_CTRL: channel off", SWRM_DP_PORT_CTRL_BANK(route.master_port, bank),
	          (uint32_t)f.offset2 << 16 | (uint32_t)f.offset1 << 8 | f.interval, 0);
}

#define SWR_SSP_50X16   (SWR_BUS_HZ * 2 / (SWR_ROWS * 16 * SWR_FRAME_SYNC_HZ))      /* 6 */
#define SWR_SSP_50X2    (SWR_BUS_HZ * 2 / (SWR_ROWS * SWR_COLUMNS * SWR_FRAME_SYNC_HZ)) /* 48 */

/*
 * The ports' registers read back from the codec and the master, bank 0 then bank 1, the frame controls (0x60, 0x70) only with
 * mic_test=4: Android never reads those two, and the first read of 0x60 after the bank switch (logs/004355-run.log) was the first read
 * with no answer, the one after which the master's command FIFO stopped taking commands (it was not flushed: swr_flush()).
 */
static void
datapath_937x_readback(void)
{
	for (uint8_t b = 0; b < 2; b++) {
		uint8_t v[5] = { 0 };
		bool got[5];

		got[0] = swr_read(codec_device, SWRS_DP_CHANNEL_ENABLE_BANK(route.codec_port, b), &v[0]);
		got[1] = swr_read(codec_device, SWRS_DP_SAMPLE_CONTROL_1_BANK(route.codec_port, b), &v[1]);
		got[2] = swr_read(codec_device, SWRS_DP_OFFSET_CONTROL_1_BANK(route.codec_port, b), &v[2]);
		got[3] = swr_read(codec_device, SWRS_DP_LANE_CONTROL_BANK(route.codec_port, b), &v[3]);
		got[4] = (test_bits & 4) && swr_read(codec_device, SWRS_SCP_FRAME_CTRL_BANK(b), &v[4]);
		note("mic: the codec's data port %u, bank %u: channels %#x%s, interval %u%s, offset %u%s, lane %u%s; frame %s%#x; the master's "
		    "port %u: %#x\n", route.codec_port + 1, b, v[0], got[0] ? "" : " (NO ANSWER)", v[1], got[1] ? "" : " (NO ANSWER)", v[2],
		    got[2] ? "" : " (NO ANSWER)", v[3], got[3] ? "" : " (NO ANSWER)", (test_bits & 4) ? "" : "(not read, mic_test=4) ", v[4],
		    route.master_port, swr_rd(SWRM_DP_PORT_CTRL_BANK(route.master_port, b)));
	}
}

/*
 * After the bank switch the codec has to answer: DEVICE_ID_0 (SCP 0x50), which answered in every run, read twice at most (the first
 * failure flushes the master's FIFO, swr_read()). A codec that does not answer then has not taken the new frame (or the master's FIFO
 * is stuck for another reason): the state is said and the run stops, unless mic_lax=1.
 */
static bool
datapath_937x_alive(const char *when)
{
	uint8_t id = 0;
	bool alive = swr_read(codec_device, 0x50, &id) || swr_read(codec_device, 0x50, &id);

	swr_state(when);
	if (alive) {
		say("mic: %s: the codec answers (DEVICE_ID_0 %#x)\n", when, id);
		return true;
	}
	say("mic: %s: THE CODEC DOES NOT ANSWER (flushed the FIFO %u times); %s\n", when, swr_flushes,
	    mic_lax ? "going on (mic_lax=1)" : "STOPPING HERE");
	return mic_lax != 0;
}

/*
 * mic_frame=0: the frame left as it is (50 x 2: Android uses it with no port enabled) and no bank switch: the port written into the bank in
 * use and the other. For a test of whether the bank switch is what the codec does not survive, not a way to record: Android's
 * ports have their data in 16 columns (DP_PORT_HCTRL hstop 15), and the frame has two. Here the master's hstop is 1, the codec's
 * (DPn_HCtrl, never written by Android) is as it is, and no half-rate command (DIV2) is given.
 */
static bool
datapath_937x_on_in_place(void)
{
	const uint8_t now = swr_rd(SWRM_MCP_STATUS) & 1;

	say("mic: mic_frame=0: the frame stays 50 x 2, no bank switch: the port in bank %u (in use) and bank %u\n", now, now ? 0 : 1);
	port_hctrl = 0x10;
	if (!put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) || !port_config_937x(now, false) ||
	    !port_config_937x(now ? 0 : 1, false)) {
		return false;
	}
	bank_now = now;
	if (!datapath_937x_alive("with the port on, the frame as it was")) {
		return false;
	}
	datapath_937x_readback();
	return true;
}

/*
 * swrm_slvdev_datapath_control(enable): the interrupts, the port into the bank not in use, the frame of 50 rows and 16 columns
 * with its "ssp period" written into that bank, the bank switch (a broadcast of the frame to the SoundWire devices), the port into the
 * other bank too. The codec's WCD_SWR_TX_CLK_RATE is not written: this tree does not (that is the WCD938x's).
 *
 * The frame's numbers, as Android has them for the bus at 9.6 MHz (swrm_get_ssp_period(): bus_clk * 2 / (row * col * 4000) = 6; MCP_FRAME_CTRL_BANK:
 * ssp - 1 in [23:16], clock divider 0 in [10:8] (swrm_get_clk_div(): 9.6 / 9.6 = 1), row index in [7:3] (SWR_ROW_50 = 1), column index in
 * [2:0] (SWR_MAX_COL = 7: 16 columns)), and the broadcast of row << 3 | col to SCP_FRAME_CTRL_BANK(bank) with command id 15, are all
 * what the log of 004355 shows written: the frame register 0x5000f, the broadcast 0x0070 <- 0x0f, the master in bank 1 after it.
 */
static bool
datapath_937x_on(void)
{
	uint8_t bank;
	uint32_t frame;

	ports_touched = true;
	swr_flushes = 0;
	port_hctrl = 0xf0;
	swr_state("before the port");
	if (mic_frame == 0) {
		return datapath_937x_on_in_place();
	}
	bank = (swr_rd(SWRM_MCP_STATUS) & 1) ? 0 : 1;
	if (!put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, SWRM_INTERRUPT_STATUS_MASK, 0) || !port_config_937x(bank, true)) {
		return false;
	}
	frame = (swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank)) & ~0xff00ffu) | 1u << 3 | 7u | (uint32_t)(SWR_SSP_50X16 - 1) << 16;
	if (!put(&tx_swr, "MCP_FRAME_CTRL (the bank to come): 50 x 16, MCLK / 1", SWRM_MCP_FRAME_CTRL_BANK(bank), frame, 0xff00ff)) {
		return false;
	}
	swr_state("the port in the bank to come, before the switch");
	broadcast(SWRS_SCP_FRAME_CTRL_BANK(bank), 1u << 3 | 7u);       /* (enable_bank_switch()) */
	bank_now = (swr_rd(SWRM_MCP_STATUS) & 1);
	say("mic: the banks switched: the master is in bank %u now (asked for %u)\n", bank_now, bank);
	if (bank_now != bank) {
		return false;
	}
	if (!datapath_937x_alive("right after the bank switch") || !port_config_937x(bank ? 0 : 1, false)) {
		return false;
	}
	if (!datapath_937x_alive("with the port in both banks")) {
		return false;
	}
	datapath_937x_readback();
	return true;
}

/*
 * swrm_slvdev_datapath_control(disable): the channel off in the bank not in use, the frame back to 50 x 2, the switch, the other bank off.
 * The master's command FIFO is flushed first if a command error is waiting in it (as the interrupt handler would), so that a run that
 * ended in one still puts the codec back.
 */
static void
datapath_937x_off(void)
{
	uint8_t bank;
	uint32_t frame;

	if (!ports_touched) {
		return;
	}
	ports_touched = false;
	broken = false;
	if (swr_rd(SWRM_INTERRUPT_STATUS) & (SWRM_INT_CMD_ERROR | SWRM_INT_WR_FIFO_OVERFLOW)) {
		swr_flush("the ports to be taken down");
	}
	if (mic_frame == 0) {
		port_off_937x(0);
		port_off_937x(1);
		port_hctrl = 0xf0;
		return;
	}
	bank = (swr_rd(SWRM_MCP_STATUS) & 1) ? 0 : 1;
	port_off_937x(bank);
	frame = (swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank)) & ~0xff00ffu) | 1u << 3 | 0u | (uint32_t)(SWR_SSP_50X2 - 1) << 16;
	(void)put(&tx_swr, "MCP_FRAME_CTRL (the bank to come): 50 x 2", SWRM_MCP_FRAME_CTRL_BANK(bank), frame, 0);
	broadcast(SWRS_SCP_FRAME_CTRL_BANK(bank), 1u << 3 | 0u);
	port_off_937x(bank ? 0 : 1);
}

/* the codec's side taken down: the port, the request, the ADC (wcd937x_enable_req() and _codec_enable_adc() POST_PMD), the mic bias */
static void
codec_937x_off(void)
{
	datapath_937x_off();
	if (!adc_touched && !bias_touched) {
		return;
	}
	broken = false;
	if (adc_touched) {
		(void)(codec_bits(WCD_ANA_TX_CH1, 0x80, 0x00) && codec_bits(WCD_ANA_TX_CH2, 0x80, 0x00) &&
		       codec_bits(WCD_ANA_TX_CH3, 0x80, 0x00) && codec_bits(WCD_ANA_TX_CH3_HPF, 0x80, 0x00) &&
		       codec_bits(WCD_CDC_DIG_CLK_CTL, 0x10, 0x00) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x08, 0x00) &&
		       codec_bits(WCD_CDC_DIG_CLK_CTL, 0x80, 0x00));
		adc_touched = false;
	}
	if (bias_touched) {
		broken = false;
		(void)(codec_bits(micb_reg(route.micbias), 0xc0, 0x00) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x00) &&
		       codec_bits(WCD_CDC_DIG_CLK_CTL, 0xf0, 0x00));
		say("mic: MIC BIAS%u and the ADC off%s\n", route.micbias, broken ? " (NOT ALL: the link did not answer)" : "");
		bias_touched = false;
	}
}

/* ---- the DSP: the codec DMA port, a device path for recording, a stream that is read ------------------ */

#define APR_SVC_ASM                             7
#define APR_SVC_ADM                             8
#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_CODEC_DMA_CONFIG           0x000102b8u
#define MIC_PORT                                mic_port        /* TX_CDC_DMA_TX_3 (0xb037) unless the WCD937x's mic_port=4 */
#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_LIVE_RECORDING                 2
#define ADM_MATRIX_AUDIO_TX                     1
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_READ_V3             0x00010db4u
#define ASM_STREAM_CMD_SET_ENCDEC_PARAM         0x00010c10u
#define ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2      0x00010da3u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_READ_V2                    0x00010dacu
#define ASM_DATA_EVENT_READ_DONE_V2             0x00010d9au
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define MIC_SESSION                             2               /* (the speakers' is 1) */
#define MIC_STREAM_PORT                         (MIC_SESSION << 8 | 1)
#define READ_TOKEN                              0x40000000u     /* | the period */
#define PCM_CHANNEL_FC                          3
#define MIC_RATE                                48000
#define MIC_PERIODS                             8
#define MIC_PERIOD_FRAMES                       960             /* 20 ms, one channel of 16 bits */
#define MIC_PERIOD_BYTES                        (MIC_PERIOD_FRAMES * 2)

static uint16_t mic_port = 0xb037;
static uintptr_t mic_memory;
static uint64_t mic_address;
static bool memory_taken, mic_mapped, mic_copp_open, mic_stream_open, mic_port_on;
static uint32_t mic_map_handle, mic_copp;
static volatile uint32_t read_ready, read_errors, reads_done;
static volatile uint32_t read_sizes[MIC_PERIODS];

static bool
mic_events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM || !(token & READ_TOKEN) || (token & 0x3fffffff) >= MIC_PERIODS) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_READ_DONE_V2) {
		if (length < 24 || payload[0] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&read_errors);
		}
		read_sizes[token & 0x3fffffff] = length >= 24 ? payload[4] : 0;
		OSIncrementAtomic((volatile SInt32 *)&reads_done);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT) {
		OSIncrementAtomic((volatile SInt32 *)&read_errors);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		read_sizes[token & 0x3fffffff] = 0;
		return true;
	}
	return false;
}

static bool
mic_read(unsigned period)
{
	uint32_t read[5] = { (uint32_t)(mic_address + 4096 * period), (uint32_t)((mic_address + 4096 * period) >> 32),
		             mic_map_handle, MIC_PERIOD_BYTES, period };

	return hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, READ_TOKEN | period, ASM_DATA_CMD_READ_V2, read, sizeof(read), 0, NULL);
}

static bool
afe_port_param(uint32_t module, uint32_t param, const void *data, uint16_t size, const char *what)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = MIC_PORT;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

/* a command of the stream's or the path's not done: refused (with what came back), or not answered at all */
static void
not_done(const char *what, bool answered, const struct hakios_apr_answer *answer, uint32_t status)
{
	if (answered) {
		say("mic: %s: REFUSED (%#x %#x)\n", what, answer->opcode, status);
	} else {
		say("mic: %s: NO ANSWER\n", what);
	}
}

/* the stream and the path, opened, mapped and routed (msm-pcm-q6 and q6adm/q6asm at a recording's open and prepare) */
static bool
dsp_path_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property, low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, 0, 0, 0 };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_LIVE_RECORDING, MIC_PORT, 0xffff, ADM_TOPOLOGY_NONE, 1, 16, MIC_RATE,
		                           { PCM_CHANNEL_FC } };
	struct {
		uint32_t mode, endpoint, topology, format;
		uint16_t bits, reserved;
	} __attribute__((packed)) reading = { 0, 0, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2, 16, 0 };
	struct {
		uint32_t param, size, frames_per_buffer, block_size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) encoder = { ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2, 28, 0, 20, 1, 16, MIC_RATE, 1, 0, { PCM_CHANNEL_FC } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_TX, 1, MIC_SESSION, 1, { 0, 0 } };
	struct hakios_apr_answer answer;
	uint32_t bytes = 0;
	bool answered;

	if (!hakios_audio_dsp_memory(&mic_memory, &mic_address, &bytes) || bytes < MIC_PERIODS * 4096) {
		say("mic: no memory the DSP can see\n");
		return false;
	}
	memory_taken = true;
	map.low = (uint32_t)mic_address;
	map.high = (uint32_t)(mic_address >> 32);
	map.size = MIC_PERIODS * 4096;
	hakios_adsp_apr_events_second(mic_events);
	if (!command("our periods for the microphone, mapped for the DSP", APR_SVC_ASM, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map,
	    sizeof(map), ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		if (unanswered) {
			held("our periods for the microphone, mapped for the DSP");
		}
		return false;
	}
	mic_mapped = true;
	mic_map_handle = answer.words[0];
	say("mic: our %u KB at %#llx are the DSP's handle %#x\n", MIC_PERIODS * 4, mic_address, mic_map_handle);
	/* (open before it is asked for: a stream the DSP did not answer for may be open all the same, and is closed) */
	mic_stream_open = true;
	answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_OPEN_READ_V3, &reading, sizeof(reading),
	    APR_WAIT_MS, &answer);
	if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
		not_done("the stream, opened for reading", answered, &answer, answer.words[1]);
		return false;
	}
	say("mic: the stream (session 2), opened for reading 16-bit linear PCM, no processing: done\n");
	answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_SET_ENCDEC_PARAM, &encoder, sizeof(encoder),
	    APR_WAIT_MS, &answer);
	if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
		not_done("the stream's format", answered, &answer, answer.words[1]);
		return false;
	}
	say("mic: the stream's format: 1 channel of 16 bits at 48 kHz: done\n");
	answered = hakios_adsp_apr(APR_SVC_ADM, MIC_PORT, 0, ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), APR_WAIT_MS, &answer);
	if (!answered) {
		held("a device path from the port");
		return false;
	}
	if (answer.opcode != ADM_CMDRSP_DEVICE_OPEN_V5 || answer.words[0] != 0) {
		not_done("a device path from the port", true, &answer, answer.words[0]);
		return false;
	}
	mic_copp_open = true;
	mic_copp = answer.words[1] & 0xffff;
	route.copp[0] = (uint16_t)mic_copp;
	say("mic: the device path from port %#x is open: COPP %u (live recording, no processing, 1 channel, 16 bits, 48 kHz)\n",
	    MIC_PORT, mic_copp);
	return command("the device path routed to session 2", APR_SVC_ADM, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route), 0,
	           NULL);
}

/* the codec DMA port: TX_CDC_DMA_TX_3, one channel of 16 bits at 48 kHz from decimator 1 (the WCD937x: mic_port, mic_dec) */
static bool
dsp_port_on(void)
{
	struct {
		uint32_t version, rate;
		uint16_t bits, format, channels, mask;
	} __attribute__((packed)) config = { 1, MIC_RATE, 16, 0, 1, (uint16_t)(1u << (wcd937x ? mic_dec : 1)) };
	uint16_t start[2] = { MIC_PORT, 0 };
	char what[96];

	snprintf(what, sizeof(what), "the port TX_CDC_DMA_TX_%u (%#x): 1 channel of 16 bits at 48 kHz, decimator %u",
	    MIC_PORT == 0xb039 ? 4 : 3, MIC_PORT, wcd937x ? mic_dec : 1);
	if (!afe_port_param(AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_CODEC_DMA_CONFIG, &config, sizeof(config), what)) {
		return false;
	}
	/* (on before it is asked for: a start the DSP did not answer may have been done, and is stopped) */
	mic_port_on = true;
	return command("the codec DMA port, started", APR_SVC_AFE, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
}

static void
dsp_off(void)
{
	uint16_t stop[2] = { MIC_PORT, 0 };

	if (mic_stream_open) {
		(void)hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_CLOSE, NULL, 0, APR_WAIT_MS, NULL);
		say("mic: the stream, closed\n");
		mic_stream_open = false;
	}
	if (mic_copp_open) {
		(void)hakios_adsp_apr(APR_SVC_ADM, (uint16_t)mic_copp, 0, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, APR_WAIT_MS, NULL);
		say("mic: the device path, closed\n");
		mic_copp_open = false;
	}
	if (mic_port_on) {
		(void)command("the codec DMA port, stopped", APR_SVC_AFE, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		mic_port_on = false;
	}
	if (mic_mapped) {
		(void)command("our periods, unmapped", APR_SVC_ASM, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &mic_map_handle,
		    sizeof(mic_map_handle), 0, NULL);
		mic_mapped = false;
	}
	hakios_adsp_apr_events_second(NULL);
	if (memory_taken) {
		hakios_audio_dsp_memory_put();
		memory_taken = false;
	}
}

/* ---- mic=4: the microphone for Darwin ------------------------------------------------------------------- */

/*
 * What the microphone hears goes into a ring, and /dev/hakios-mic gives it to Darwin's audio server
 * (HakiosAudio.driver's device "Codec", components/audio/audio_plugin.c): 16-bit samples, one channel,
 * 48 kHz. The path is up only while the device is open (the audio server opens it when its input
 * starts and closes it when it stops), and a read never waits: it gives what has come, keeping the
 * reader about 40 ms behind the DSP (it comes in 20 ms periods), and nothing until that much is
 * there; the audio server makes up the rest with silence.
 */
#define RING_FRAMES             16384           /* 341 ms; a power of two */
#define RING_KEEP               1920            /* 40 ms: how far behind the DSP a reader is kept */
#define RING_MOST               4800            /* 100 ms: more than this waiting, and the oldest is skipped */

static int16_t *ring;
static volatile uint64_t ring_written;          /* frames put into the ring since the device was made */
static uint64_t ring_read;                      /* frames taken from it (one reader: the audio server) */
static bool ring_primed;                        /* the reader is RING_KEEP behind; false after it ran dry */
static uint64_t ring_skipped, ring_dry;         /* frames skipped, reads that found too little: said when Darwin stops */
static volatile uint32_t darwin_wants;             /* the device is open */
static volatile bool stopping;                  /* the run ends (hakios_mic_dsp_down()) */

static void
ring_put(const int16_t *samples, uint32_t count)
{
	uint64_t at = ring_written;

	for (uint32_t i = 0; i < count; i++) {
		ring[(at + i) % RING_FRAMES] = samples[i];
	}
	__atomic_store_n(&ring_written, at + count, __ATOMIC_RELEASE);
}

static int
mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE), avail, want;
	int error = 0;
	bool dry;

	if (ring == NULL || uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint64_t)uio_resid(uio) / 2;
	avail = written - ring_read;
	if (avail > RING_MOST) {
		ring_skipped += avail - RING_KEEP;
		ring_read = written - RING_KEEP;
		avail = RING_KEEP;
	}
	if (!ring_primed && avail < RING_KEEP) {
		return 0;
	}
	dry = avail < want;
	/* (what a fault kept from the reader is not taken: it is there for the next read, as if this one had not been) */
	while (want > 0 && avail > 0) {
		uint64_t at = ring_read % RING_FRAMES, n = want < avail ? want : avail;

		n = n < RING_FRAMES - at ? n : RING_FRAMES - at;
		error = uiomove((caddr_t)&ring[at], (int)(n * 2), uio);
		if (error != 0) {
			return error;
		}
		ring_read += n;
		want -= n;
		avail -= n;
	}
	ring_dry += dry;
	ring_primed = !dry;
	return 0;
}

static int
mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int error = reader_open("hakios-mic");

	if (error != 0) {
		return error;
	}
	darwin_wants = 1;
	return 0;
}

/* (on the last close) */
static int
mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_wants = 0;
	reader_close();
	return 0;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_dev_open, .d_close = mic_dev_close, .d_read = mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- listening ---------------------------------------------------------------------------------------------- */

static uint32_t mic_secs = 10;

/*
 * The stream run, read for mic_secs (for_darwin: while Darwin has the device open): how loud it is, every
 * second (for Darwin: the first three, then every 30th); into the recording with rec_sound_mic=1; for
 * Darwin into the ring. False if it broke off: the stream not run, its reads not sent, nothing heard
 * for 1.5 s, or a write that did not read back.
 */
static bool
listen(bool for_darwin)
{
	uint32_t run[3] = { 0, 0, 0 }, frames = 0, seconds = 0, peak = 0, periods = 0, empty = 0;
	int64_t sum = 0;
	uint64_t squares = 0;
	unsigned next = 0;
	bool unmuted = false, settled = false, tapping = false, heard_nothing = false, settle_failed = false, unmute_failed = false;
	uint64_t began = mach_absolute_time(), now, elapsed_ms, heard_ms = 0;   /* (heard_ms: the last period with samples) */
	struct hakios_apr_answer answer = { 0 };
	bool answered;
	/* the WCD937x: a line every half second, and the motor's 175.5 Hz in each (a Goertzel filter) */
	const uint32_t window = wcd937x ? MIC937_WINDOW_FRAMES : MIC_RATE;
	struct mic937_tone tone = { 0, 0, 0 };
	uint32_t tone_at[64] = { 0 }, before = 0, during = 0;
	unsigned windows = 0;
	const bool tap_run = wcd937x && tap == 1;

	read_ready = 0;
	reads_done = read_errors = 0;
	answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), APR_WAIT_MS, &answer);
	if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
		not_done("the session, run", answered, &answer, answer.words[1]);
		return false;
	}
	say("mic: the session 2, run: done\n");
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		if (!mic_read(p)) {
			say("mic: a read could not be sent\n");
			return false;
		}
	}
	if (wcd937x) {
		say("mic: LISTENING (AMIC%u, ADC%u, decimator %u, port %#x): %u reads of 20 ms given to the DSP%s\n", route.amic, route.adc,
		    mic_dec, mic_port, MIC_PERIODS, for_darwin ? ", for Darwin" : "");
		if (!for_darwin) {
			say("mic: for %u s, a line every half second\n", mic_secs);
		}
	} else if (for_darwin) {
		say("mic: LISTENING for Darwin: %u reads of 20 ms given to the DSP\n", MIC_PERIODS);
	} else {
		say("mic: LISTENING: %u reads of 20 ms given to the DSP; for %u s\n", MIC_PERIODS, mic_secs);
	}
	for (;;) {
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &now);
		elapsed_ms = now / NSEC_PER_MSEC;
		if (wcd937x) {
			/* tx-macro's work items: the hold and the filter at 50 ms, tx_unmute_delay (150 ms) for the PGA */
			/*
			 * A step that does not go through (a codec that does not answer, a register that does not read back) is said and
			 * listened on from: the run broke off here at 50 ms before, with no read of the DSP's back yet, and said nothing
			 * of the DSP (logs/004355-run.log). The run is a failure at its end all the same.
			 */
			if (!settled && !settle_failed && elapsed_ms >= 50) {
				settled = dec937_settled_now();
				if (!settled) {
					say("mic: the 50 ms step (the hold let go, the high-pass back) did not go through: listening on\n");
					settle_failed = true;
					broken = false;
				}
			}
			if (!unmuted && !unmute_failed && elapsed_ms >= 150) {
				unmuted = dec937_unmute();
				if (!unmuted) {
					say("mic: the 150 ms step (unmuted) did not go through: listening on\n");
					unmute_failed = true;
					broken = false;
				}
			}
		} else {
			if (!unmuted && elapsed_ms >= 200) {            /* TX_MACRO_AMIC_UNMUTE_DELAY_MS */
				unmuted = dec1_unmute();
			}
			if (!settled && elapsed_ms >= 300) {            /* TX_MACRO_AMIC_HPF_DELAY_MS */
				settled = dec1_settled();
			}
		}
		/* (once in a run: Darwin's later recordings, mic=4, are not shaken again) */
		if (tap == 1 && elapsed_ms >= 2000 && elapsed_ms < 3000) {
			hakios_haptic_pretend(20000);
			tapping = true;
		} else if (tap == 1 && elapsed_ms >= 3000) {
			hakios_haptic_pretend(0);
			tapping = false;
			tap = 2;
		}
		/* (and the run's end, at every level: hakios_mic_dsp_down() waits for this under mic_lock) */
		if ((for_darwin ? !darwin_wants : elapsed_ms >= mic_secs * 1000ull) || stopping || broken) {
			break;
		}
		/*
		 * Nothing with samples in it for 1.5 s: no read has come back, or the reads are refused or come
		 * back empty, or the DSP has stopped answering them. Asking again would go on for good, saying nothing.
		 */
		if (elapsed_ms - heard_ms > 1500) {
			if (reads_done == 0) {
				say("mic: NO READ HAS COME BACK in 1.5 s\n");
			} else {
				say("mic: NOTHING HEARD in 1.5 s (%u reads came back, %u errors): STOPPED\n", reads_done, read_errors);
			}
			heard_nothing = true;
			break;
		}
		if (!(read_ready & (1u << next))) {
			sleep_ms(2);
			continue;
		}
		OSBitAndAtomic(~(1u << next), &read_ready);
		{
			int16_t *samples = (int16_t *)(mic_memory + 4096 * next);
			uint32_t got = read_sizes[next] / 2;
			int16_t stereo[2 * 240];

			hakios_cache_invalidate((uintptr_t)samples, (uintptr_t)samples + MIC_PERIOD_BYTES);
			got = got > MIC_PERIOD_FRAMES ? MIC_PERIOD_FRAMES : got;
			empty += got == 0;
			if (got > 0) {
				heard_ms = elapsed_ms;
			}
			for (uint32_t i = 0; i < got; i++) {
				int32_t v = samples[i];
				uint32_t a = (uint32_t)(v < 0 ? -v : v);

				sum += v;
				squares += (uint64_t)((int64_t)v * v);
				peak = a > peak ? a : peak;
				if (wcd937x) {
					mic937_tone_add(&tone, samples[i]);
				}
			}
			frames += got;
			if (for_darwin) {
				ring_put(samples, got);
			}
			if (hakios_audio_recording_mic()) {
				for (uint32_t i = 0; i < got; i += 240) {
					uint32_t n = got - i < 240 ? got - i : 240;

					for (uint32_t j = 0; j < n; j++) {
						stereo[2 * j] = stereo[2 * j + 1] = samples[i + j];
					}
					hakios_audio_record_fed(stereo, n);
				}
			}
		}
		periods++;
		if (!mic_read(next)) {
			/* (that period would never come back, and this would wait on it for good, saying nothing) */
			say("mic: period %u could not be asked for again: STOPPED\n", next);
			broken = true;
			break;
		}
		next = (next + 1) % MIC_PERIODS;
		if (frames >= window) {
			uint64_t mean_square = squares / frames;
			uint32_t rms = 0;
			int db10, peak_db10;

			while ((uint64_t)(rms + 1) * (rms + 1) <= mean_square) {
				rms++;
			}
			/* 20 log10(rms / 32768), in tenths, by a table of halvings: good enough to tell loud from quiet */
			db10 = mic937_dbfs10(rms);
			peak_db10 = mic937_dbfs10(peak);
			seconds++;
			if (wcd937x) {
				uint32_t amplitude = mic937_tone_amplitude(&tone);
				uint64_t share = mean_square ? (uint64_t)amplitude * amplitude * 50 / mean_square : 0;      /* (% of the energy) */

				if (windows < 64) {
					tone_at[windows] = amplitude;
				}
				windows++;
				/*
				 * Every window, with the peak in dBFS: a run's own (mic_secs) for its first 40 (20 s) and every 10th (5 s) after;
				 * Darwin's recording (the recording's windows, counted from its start) for its first 60 (30 s) and every 10th after
				 * (logs/015157-run.log said six windows of a five-second recording and left the rest to be guessed).
				 */
				if (mic937_window_said(for_darwin, windows)) {
					say("mic: t %u.%u s: %u frames (%u periods, %u empty), level %s%u.%u dBFS (rms %u), peak %u (%s%u.%u dBFS), mean %lld, "
					    "175.5 Hz %u (%llu%% of the energy); reads %u, errors %u%s%s\n", windows / 2, windows % 2 * 5, frames,
					    periods, empty, mic937_db_sign(db10), mic937_db_whole(db10), mic937_db_tenth(db10), rms, peak,
					    mic937_db_sign(peak_db10), mic937_db_whole(peak_db10), mic937_db_tenth(peak_db10), sum / (int64_t)frames,
					    amplitude, (unsigned long long)share, reads_done, read_errors, unmuted ? "" : " (muted)",
					    settled ? "" : " (settling)");
				}
				tone = (struct mic937_tone){ 0, 0, 0 };
			} else if (!for_darwin || seconds <= 3 || seconds % 30 == 0) {
				say("mic: second %u: %u frames (%u periods, %u empty), level %s%u.%u dBFS (rms %u), peak %u, mean %lld; "
				    "reads %u, errors %u%s%s\n", seconds, frames, periods, empty, mic937_db_sign(db10), mic937_db_whole(db10),
				    mic937_db_tenth(db10), rms, peak, sum / (int64_t)frames, reads_done, read_errors, unmuted ? "" : " (muted)",
				    settled ? "" : " (settling)");
			}
			frames = periods = empty = peak = 0;
			sum = 0;
			squares = 0;
		}
	}
	if (tapping) {
		/* (a recording that ended while the motor ran: it is not run again in the next) */
		hakios_haptic_pretend(0);
		tap = 2;
	}
	if (tap_run) {
		if (mic937_tap_seen(tone_at, windows < 64 ? windows : 64, &before, &during)) {
			say("mic: THE MOTOR'S 175.5 Hz IS IN THE SAMPLES: %u while it ran (2.0 to 3.5 s), %u before it (0.5 to 2.0 s): this path "
			    "hears AMIC%u\n", during, before, route.amic);
		} else {
			say("mic: the motor's 175.5 Hz was NOT seen: %u while it ran, %u before it (%u half seconds heard; haptic=5 with mic_tap=1 "
			    "is what runs the motor, and 7 half seconds are needed)\n", during, before, windows);
		}
	}
	return !heard_nothing && !broken && !settle_failed && !unmute_failed;
}

static void
undo(void)
{
	dsp_off();
	dec937_off();
	codec_937x_off();
	dec1_off();
	va_mic_off();
	master_off();
	tx_clocks_off();
	pins_restore();
	reset_restore();
	clocks_off();
}

/*
 * Everything up to the stream's run, in a recording's order; false if any of it fails. (Not all of it
 * sets `broken': a vote refused, a link that does not come up, a codec that does not show up do not.)
 */
/*
 * mic_vreg=1: the codec's supply L10A (ldoa10: cdc-vdd-ldo-rxtx and cdc-vddpx-1, 1.72 to 1.832 V in the tree) voted to
 * 1.8 V, HPM, on, before the reset is let go. It is only ever raised, never switched off here: the Bluetooth's I/O supply
 * is the same rail. The mic bias supply (BoB) and L15A (headphones) are not asked for at these levels. A vote that fails is
 * said, and the run goes on: the codec may well be powered already.
 */
extern int hakios_rpmh_vreg_set(const char *res, unsigned mv);

static void
codec_supply(void)
{
	int error = EBUSY;

	if (!mic_vreg) {
		say("mic: the codec's supplies are as the boot chain left them (mic_vreg=1 votes L10A, ldoa10, to 1.8 V)\n");
		return;
	}
	for (int tries = 0; tries < 10 && error == EBUSY; tries++) {
		error = hakios_rpmh_vreg_set("ldoa10", 1800);
		if (error == EBUSY) {
			sleep_ms(20);
		}
	}
	say("mic: the codec's supply L10A (ldoa10) voted to 1.8 V: %s (error %d); left on (never switched off here: Bluetooth "
	    "shares it)\n", error ? "FAILED, going on" : "done", error);
}

static bool
path_up(void)
{
	if (!clocks_on()) {
		say("mic: the clocks were not all given: the blocks are not touched\n");
		return false;
	}
	if (wcd937x) {
		codec_supply();
	}
	if (!reset_release() || !pins_on() || !tx_clocks_on() || !master_on()) {
		return false;
	}
	sleep_ms(5);    /* ("5 ms for SoundWire's auto-enumeration", wcd938x_bind()) */
	if ((codec_device = codec_wait()) == 0) {
		return false;
	}
	swr_write(0xf, SWRS_SCP_INT_STATUS_MASK_1, 0x04, 0xf);  /* (swrm_runtime_resume(): broadcast) */
	sleep_ms(10);
	if (!quiet) {
		codec_look();
	}
	if (level < 3) {
		return true;
	}
	if (wcd937x) {
		/*
		 * The codec as wcd937x_bind() leaves it; the stream, the path and the port (the DAI's prepare comes before DAPM powers the
		 * widgets up); then DAPM's order for a capture: the mic bias, the decimator's muxes, the ADC and its request, and the SoundWire
		 * port when the mixer is powered.
		 */
		say("mic: the microphone: AMIC%u, ADC%u (SMIC MUX %s), MIC BIAS%u, the codec's data port %u on the master's port %u, decimator %u, "
		    "AFE port %#x\n", route.amic, route.adc, route.smic == 0 ? "ZERO" : route.smic == 1 ? "ADC0" : "ADC2", route.micbias,
		    route.codec_port + 1, route.master_port, mic_dec, mic_port);
		return codec_init_937x() && dsp_path_on() && dsp_port_on() && (!adc_on || micbias_937x_on()) && dec937_on() &&
		       (!adc_on || adc_937x_on()) && datapath_937x_on();
	}
	/* the stream and path, the port's format and start, the codec's widgets */
	return bolero_look() && codec_init() && dsp_path_on() && dsp_port_on() && dec1_on() && (!adc_on || adc1_on()) &&
	       datapath_on();
}

/*
 * mic=4: the path up whenever Darwin opens /dev/hakios-mic, down when it closes it; after three
 * recordings that broke off, no more until the run ends. After one that broke off, the next waits
 * until Darwin has closed the device and opened it again, and RETRY_MS at least: its audio server
 * may well open it again at once.
 */
#define RETRY_MS                1000

static void
for_darwin(void)
{
	int major = cdevsw_add(-1, &mic_cdevsw);
	unsigned recordings = 0, failures = 0;

	ring = kalloc_data(RING_FRAMES * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	if (ring == NULL || major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") == NULL) {
		say("mic: /dev/hakios-mic cannot be made\n");
		return;
	}
	say("mic: THE MICROPHONE IS DARWIN'S (/dev/hakios-mic) from here on, until the run ends: it listens only while Darwin records\n");
	while (!stopping) {
		uint64_t began, ns;
		bool failed, closed;

		if (!darwin_wants) {
			sleep_ms(20);
			continue;
		}
		lck_mtx_lock(&mic_lock);
		if (stopping) {
			lck_mtx_unlock(&mic_lock);
			break;
		}
		recordings++;
		quiet = recordings > 1;
		ring_primed = false;
		ring_skipped = ring_dry = 0;
		ring_read = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE);
		began = mach_absolute_time();
		say("mic: Darwin records (%u): the path up%s\n", recordings, quiet ? " (the lines that say all went well are not said again)" :
		    "");
		failed = !path_up() || !listen(true) || broken;
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		say("mic: Darwin's recording %u %s after %llu.%llu s; last: %s; %llu frames skipped as too late, %llu reads found too little\n",
		    recordings, failed ? "BROKE OFF" : "ended", ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / (NSEC_PER_SEC / 10), last_write,
		    ring_skipped, ring_dry);
		undo();
		lck_mtx_unlock(&mic_lock);
		if (dsp_held) {
			break;          /* (said where the DSP did not answer) */
		}
		if (failed) {
			broken = false;
			if (++failures >= 3) {
				say("mic: three recordings broke off: the microphone stays off until the run ends\n");
				break;
			}
			closed = false;
			for (unsigned waited = 0; (!closed || waited < RETRY_MS) && !stopping; waited += 20) {
				closed = closed || !darwin_wants;
				sleep_ms(20);
			}
		}
	}
}

/*
 * boot-arg jack=1 (0 off, default; 1 detect; the WCD937x, with mic=0, 2 or 3; not mic=4; jack=2, route, is not written yet; jack_secs=N how long, default 60, at most 600): the headphone jack's plug detection, looked at for jack_secs seconds (default 60,
 * at most 600) once the codec answers on SoundWire. The codec's MBHC is set up as the vendor's wcd_mbhc_initialise() does (the writes are read back; undo() takes them back by
 * the codec's reset), then RESULT_3 (the switch level) and INTR_STATUS_0 (SW_DET) are read every 100 ms; on a change the raw bytes are said, and
 * "jack: plugged (headphone|headset)" / "jack: unplugged": plugged is typed by the vendor's ADC measurement with MIC BIAS 2 on. The state is hw.audio.jack (0 unplugged,
 * 1 headphone, 2 headset, -1 not watched). Nothing is routed: jack=2 (route the sound to the jack) is not written.
 */
static uint32_t jack;           /* boot-arg jack=N: 0 off, 1 detect (2 would route: not written; taken as 1) */
static uint32_t jack_secs = 60; /* boot-arg jack_secs=N */
static int jack_now = -1;

SYSCTL_NODE(_hw, OID_AUTO, audio, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "audio");
SYSCTL_INT(_hw_audio, OID_AUTO, jack, CTLFLAG_RD | CTLFLAG_LOCKED, &jack_now, 0, "headphone jack: -1 not watched, 0 unplugged, 1 headphone, 2 headset");

/* wcd_mbhc_initialise(), with this phone's configuration (sm6150.c: no USB-C, no moisture, no ground detect) */
static bool
jack_init(void)
{
	return codec_bits(JACK937_MBHC_NEW_INT_MECH_DET, 0x1f, 0x08) &&             /* hph_pull_up_control_v2: 2.0 uA */
	       codec_bits(JACK937_ANA_MBHC_MECH, 0x10, 0x10) &&                     /* HPHL_PLUG_TYPE = hphl_swh (1) */
	       codec_bits(JACK937_ANA_MBHC_MECH, 0x08, 0x08) &&                     /* GND_PLUG_TYPE = gnd_swh (1) */
	       codec_bits(JACK937_ANA_MBHC_MECH, 0x01, 0x01) &&                     /* SW_HPH_LP_100K_TO_GND */
	       codec_bits(JACK937_ANA_MBHC_MECH, 0x04, 0x04) &&                     /* HS_L_DET_PULL_UP_COMP_CTRL */
	       codec_bits(JACK937_ANA_MBHC_MECH, 0x80, 0x80) &&                     /* L_DET_EN */
	       codec_bits(JACK937_MBHC_NEW_PLUG_DETECT, 0x0f, 9) &&                 /* INSREM_DBNC: 256 ms */
	       codec_bits(JACK937_MBHC_NEW_CTL_1, 0x03, 2) &&                       /* BTN_DBNC: 16 ms */
	       codec_bits(JACK937_ANA_MICB2_RAMP, 0x1c, 0x0c) && codec_bits(JACK937_ANA_MICB2_RAMP, 0x80, 0x80) &&   /* micb ramp */
	       codec_bits(JACK937_ANA_MBHC_ELECT, 0x01, 0x01) &&                    /* mbhc_bias */
	       codec_bits(JACK937_MBHC_NEW_CTL_1, 0x80, 0x80) &&                    /* clk_setup */
	       codec_bits(JACK937_MBHC_NEW_CTL_2, 0x03, JACK937_HS_VREF_VAL);       /* wcd_program_hs_vref() */
}

/*
 * wcd_measure_adc_continuous() with MIC BIAS 2 on (wcd937x_micbias_control(MICB_ENABLE)): the voltage on the jack's microphone pin, mV.
 * Taken after the plug is seen, and the bias and the FSM put back off. 0 if a write failed.
 */
static uint32_t
jack_measure_mv(void)
{
	uint8_t adc = 0;
	uint32_t mv;

	if (!codec_bits(WCD_CDC_DIG_CLK_CTL, 0xe0, 0xe0) || !codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) ||
	    !codec_bits(WCD_MICB2_TEST_CTL_2, 0x01, 0x01) || !codec_bits(JACK937_ANA_MICB2, 0x3f, JACK937_MICB2_VOUT) ||
	    !codec_bits(JACK937_ANA_MICB2, 0xc0, 0x40)) {
		return 0;
	}
	sleep_ms(20);
	if (!codec_bits(JACK937_ANA_MBHC_ELECT, 0x06, 0x00) || !codec_bits(JACK937_MBHC_NEW_CTL_1, 0x10, 0x10) ||
	    !codec_bits(JACK937_MBHC_NEW_CTL_1, 0x08, 0x00) || !codec_bits(JACK937_ANA_MBHC_ELECT, 0x80, 0x00) ||
	    !codec_bits(JACK937_MBHC_NEW_CTL_2, 0x70, 0x10) || !codec_bits(JACK937_ANA_MBHC_ELECT, 0x80, 0x80) ||
	    !codec_bits(JACK937_MBHC_NEW_CTL_1, 0x08, 0x08)) {
		return 0;
	}
	for (int i = 0; i < 3; i++) {
		sleep_ms(3);
		if (!swr_read(codec_device, JACK937_MBHC_NEW_ADC_RESULT, &adc)) {
			break;
		}
	}
	(void)codec_bits(JACK937_MBHC_NEW_CTL_1, 0x08, 0x00);
	(void)codec_bits(JACK937_ANA_MBHC_ELECT, 0x80, 0x00);
	(void)codec_bits(JACK937_ANA_MICB2, 0xc0, 0x00);
	mv = jack937_adc_mv(adc, JACK937_ADC_MICBIAS_MV);
	say("jack: ADC %#04x = %u mV on the microphone pin\n", adc, mv);
	return mv == 0 ? 1 : mv;
}

static void
jack_watch(void)
{
	uint8_t last = 0xff, r3, st, mech = 0;
	int plugged = -1;

	if (!jack_init()) {
		say("jack: the MBHC could not be set up: not watched\n");
		return;
	}
	say("jack: MBHC set up as wcd_mbhc_initialise() does; watching for %u s (RESULT_3 %#x, INTR_STATUS_0 %#x: SW_DET 0x10)\n", jack_secs,
	    JACK937_ANA_MBHC_RESULT_3, JACK937_INTR_STATUS_0);
	for (unsigned ms = 0; ms < jack_secs * 1000 && !stopping && !broken; ms += 100) {
		if (!swr_read(codec_device, JACK937_ANA_MBHC_RESULT_3, &r3) || !swr_read(codec_device, JACK937_INTR_STATUS_0, &st) ||
		    !swr_read(codec_device, JACK937_ANA_MBHC_MECH, &mech)) {
			say("jack: a read failed: stopped\n");
			break;
		}
		if (r3 != last) {
			int now = (r3 & JACK937_SWCH_LEVEL_REMOVE) ? 0 : 1;

			say("jack: RESULT_3 %#04x (switch level %s), INTR_STATUS_0 %#04x (SW_DET %s), MECH %#04x\n", r3,
			    now ? "plug in" : "removed", st, (st & JACK937_IRQ_SW_DET) ? "pending" : "clear", mech);
			if (now != plugged) {
				plugged = now;
				if (!now) {
					jack_now = JACK937_UNPLUGGED;
					say("jack: unplugged\n");
				} else {
					uint32_t mv;
					enum jack937_state t;

					sleep_ms(300);  /* (the insertion's debounce, then the typing) */
					mv = jack_measure_mv();
					t = mv ? jack937_type(mv) : JACK937_HEADPHONE;
					jack_now = (int)t;
					say("jack: plugged (%s)\n", mv == 0 ? "typing failed, taken as headphone" : t == JACK937_HEADSET ? "headset" :
					    t == JACK937_HIGH_HPH ? "high impedance, taken as headphone" : "headphone");
				}
			}
			last = r3;
		}
		sleep_ms(100);
	}
	jack_now = -1;
	say("jack: not watched any more\n");
}

static void
mic_thread(__unused void *parameter, __unused wait_result_t result)
{
	say("mic: level %u: %s\n", level, level == 1 ? "a look, after the LPASS's votes and clocks; nothing written to the codec" :
	    level == 2 ? "the codec brought up to answer on SoundWire, nothing of it set; then all undone" :
	    level == 3 ? "the main microphone, as Android records from it, listened to; then all undone" :
	    "the main microphone for Darwin (/dev/hakios-mic), up while Darwin records");
	if (level == 4) {
		for_darwin();
	} else {
		lck_mtx_lock(&mic_lock);
		if (stopping) {
			/* (the run ended before this began: nothing is brought up after hakios_mic_dsp_down() has undone it) */
			say("mic: the run has ended: nothing brought up\n");
		} else if (level == 1) {
			if (clocks_on()) {
				sleep_ms(10);
				look();
			} else {
				say("mic: the clocks were not all given: the blocks are not touched\n");
			}
		} else {
			bool done = path_up();

			if (done && jack && wcd937x) {
				jack_watch();
			}
			done = done && (level < 3 || listen(false));

			say("mic: %s; last: %s\n", !done || broken ? "STOPPED" : level >= 3 ? "listened" : "done", last_write);
		}
		undo();
		lck_mtx_unlock(&mic_lock);
	}
	running = false;
	say("mic: done\n");
	thread_terminate(current_thread());
}

/*
 * The WCD937x's boot-args for levels 3 and 4: the microphone's way (mic_input 0, 1 or 3: another is said and left at 1), the decimator,
 * the DMA port, the gain; what the run does at once (mic_secs 3 by default; with mic_tap=1 at least 5, for the tone to be seen).
 */
static void
mic937_args(void)
{
	uint32_t input = 1;

	mic_secs = 3;
	PE_parse_boot_argn("mic_input", &input, sizeof(input));
	PE_parse_boot_argn("mic_dec", &mic_dec, sizeof(mic_dec));
	PE_parse_boot_argn("mic_port", &mic_portn, sizeof(mic_portn));
	PE_parse_boot_argn("mic_gain", &mic_gain, sizeof(mic_gain));
	PE_parse_boot_argn("mic_vol", &mic_vol, sizeof(mic_vol));
	PE_parse_boot_argn("mic_lax", &mic_lax, sizeof(mic_lax));
	if (!mic937_route_for(input, &route)) {
		say("mic: mic_input=%u: there is no route for it (0 silence, 1 AMIC1, 3 AMIC3): taking 1\n", input);
		input = 1;
		(void)mic937_route_for(input, &route);
	}
	smic_input = input;
	if (mic_dec > MIC937_DEC_MAX) {
		say("mic: mic_dec=%u: the decimators are 0 to %u: taking 0\n", mic_dec, MIC937_DEC_MAX);
		mic_dec = 0;
	}
	if (mic937_port_for(mic_portn) == 0) {
		say("mic: mic_port=%u: 3 (TX_CDC_DMA_TX_3) or 4 (TX_CDC_DMA_TX_4): taking 3\n", mic_portn);
		mic_portn = 3;
	}
	mic_port = (uint16_t)mic937_port_for(mic_portn);
	if (mic_gain > MIC937_GAIN_MAX) {
		say("mic: mic_gain=%u: 0 to %u: taking %u\n", mic_gain, MIC937_GAIN_MAX, MIC937_GAIN_MAX);
		mic_gain = MIC937_GAIN_MAX;
	}
	if (mic_vol > MIC937_VOL_MAX) {
		say("mic: mic_vol=%u: 0 to %u dB: taking %u\n", mic_vol, MIC937_VOL_MAX, MIC937_VOL_MAX);
		mic_vol = MIC937_VOL_MAX;
	}
}

void
hakios_mic_dsp_up(void)
{
	thread_t thread;

	PE_parse_boot_argn("jack", &jack, sizeof(jack));
	PE_parse_boot_argn("jack_secs", &jack_secs, sizeof(jack_secs));
	jack_secs = jack_secs < 1 ? 1 : jack_secs > 600 ? 600 : jack_secs;
	if (!PE_parse_boot_argn("mic", &level, sizeof(level)) || level == 0) {
		if (jack == 0) {
			return;
		}
		level = 2;              /* (jack=N alone: the codec brought up to answer, then watched, then undone) */
	}
	if (level == 4 && jack) {
		say("jack: not watched with mic=4 (the codec is up only while Darwin records)\n");
		jack = 0;
	}
	if (jack >= 2) {
		say("jack=%u: routing the sound to the jack is not written: detecting only\n", jack);
	}
	wcd937x = false;
	if (!hakios_board_has(HAKIOS_HAS_MIC_WCD938X)) {
		/*
		 * The Mi 9T's WCD937x: its numbers are mic_sm7150.h's until its board and SoC files carry them. Only that board
		 * (and only with the SM7150 audio DSP the rest of it needs) is let through; any other is as before.
		 */
		if (mic937_board_is_ours(hakios_board()->name, hakios_board()->soc) && hakios_board_has(HAKIOS_HAS_ADSP_SM7150)) {
			wcd937x = true;
		} else {
			/* the codec, its pins and its SoundWire wiring below are one phone's */
			say("mic: disabled: this board's board.dts lists no \"mic-wcd938x\"\n");
			level = 0;
			return;
		}
	}
	if (wcd937x) {
		if (level > mic937_level(level)) {
			say("mic: level %u asked for: on this board (a WCD937x) the levels are 1 (a look), 2 (the codec answering on SoundWire), "
			    "3 (listening) and 4 (Darwin's microphone); running level %u\n", level, mic937_level(level));
		}
		level = mic937_level(level);
		PE_parse_boot_argn("mic_vreg", &mic_vreg, sizeof(mic_vreg));
		PE_parse_boot_argn("mic_slew", &mic_slew, sizeof(mic_slew));
		say("mic: the Mi 9T's WCD937x (the numbers are mic_sm7150.h's): mic_vreg=%u mic_slew=%u\n", mic_vreg, mic_slew);
		if (level >= 3) {
			mic937_args();
		}
	} else {
		if (hakios_board()->pins.tlmm == 0 || hakios_board()->lpass.tx_macro == 0) {
			say("mic: disabled: the SoC file does not say where the pins and the audio subsystem's blocks are (pins { }, lpass { })\n");
			level = 0;
			return;
		}
		if (!hakios_board()->mic.wired) {
			say("mic: disabled: the board file does not say which pin the codec's reset is on (mic { })\n");
			level = 0;
			return;
		}
		level = level > 4 ? 4 : level;
	}
	blocks_from_board();
	PE_parse_boot_argn("mic_secs", &mic_secs, sizeof(mic_secs));
	if (!wcd937x) {
		PE_parse_boot_argn("mic_input", &smic_input, sizeof(smic_input));
	}
	PE_parse_boot_argn("mic_adc", &adc_on, sizeof(adc_on));
	PE_parse_boot_argn("mic_main", &main_timing, sizeof(main_timing));
	PE_parse_boot_argn("mic_test", &test_bits, sizeof(test_bits));
	PE_parse_boot_argn("mic_frame", &mic_frame, sizeof(mic_frame));
	PE_parse_boot_argn("mic_div2", &mic_div2, sizeof(mic_div2));
	mic_div2 = mic_div2 > 1 ? 1 : mic_div2;
	mic_frame = mic_frame > 1 ? 1 : mic_frame;
	PE_parse_boot_argn("mic_tap", &tap, sizeof(tap));
	if (wcd937x && level >= 3) {
		if (main_timing) {
			say("mic: mic_main=%u does not apply to this codec: ignored\n", main_timing);
			main_timing = 0;
		}
		if (tap == 1 && mic_secs < 5) {
			say("mic: mic_tap=1: listening for 5 s, not %u (the tone is looked for from 2 s to 3.5 s)\n", mic_secs);
			mic_secs = 5;
		}
		say("mic: level %u: AMIC%u via ADC%u, decimator %u, AFE port %#x, gain %u, vol %u dB, mic_secs %u, mic_tap %u, mic_lax %u, mic_frame %u, mic_div2 %u\n",
		    level, route.amic, route.adc, mic_dec, mic_port, mic_gain, mic_vol, mic_secs, tap, mic_lax, mic_frame, mic_div2);
	}
	mic_secs = mic_secs < 1 ? 1 : mic_secs > 600 ? 600 : mic_secs;
	stopping = false;               /* (a DSP started again after it gave up: board/adsp.c, adsp_restart) */
	running = true;
	if (kernel_thread_start(mic_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		return;
	}
	thread_deallocate(thread);
}

void
hakios_mic_dsp_down(void)
{
	stopping = true;
	if (running) {
		lck_mtx_lock(&mic_lock);
		undo();
		lck_mtx_unlock(&mic_lock);
	}
}
