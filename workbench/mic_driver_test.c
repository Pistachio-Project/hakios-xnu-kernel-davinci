/*
 * Where the microphones' driver (drivers/board/mic.c) takes the audio subsystem's blocks
 * and pins from. The driver is compiled as it is into a host program; the registers are memory that
 * keeps what is written, and the TX SoundWire master, where a scenario wants it, a model of its link and
 * command FIFO, and the devices on its bus as registers. What is tested, on a
 * made-up SoC whose lpass { } is no real chip's: the SoundWire pins the driver sets up are the SoC file's
 * swr-tx-pins, their slew fields its swr-tx-slew, and no other pin is touched; the hardware control
 * register it clears a bit of and puts back is the one tx-swr-hctl names, in its page. The audio DSP is a
 * script of answers: its refusals are named, the votes for the subsystem's blocks given back with their
 * handles. And the run's lines, kept, are said again at its end as they were said.
 *
 * The Mi 9T's WCD937x (mic_sm7150.h) is tested on the same fake registers, at the addresses it has them: its pins (the SoundWire
 * ones, the reset pin of the LPASS's own block, bolero's slew registers) are the only ones written and are put back, the VA
 * macro and any hardware control register are not touched, one LPASS vote is asked for, the TX device is found by its ID. Its
 * levels 3 and 4 are run with a DSP that answers by what it is asked and hands each read back with a tone in it (the motor's
 * 175.5 Hz from 2 s to 3 s of samples): the codec's registers in Android's order (the SoundWire log), the SoundWire master's bank
 * switch modelled, the TX macro's page and the master's ports checked for any write that is not decimator 0's and port 2's, and
 * the whole put back at the end, the mic biases first.
 *
 *   mic_driver_test SCENARIO
 */
#include "fakekernel.h"
#include <unistd.h>

extern char log_text[];

/* ---- registers: memory that keeps what is written, and where writes went ------------------------------ */

#define CELLS   4096
static struct { uint64_t address; uint32_t value; } cells[CELLS];
static unsigned cell_count;
static uint64_t writes[CELLS];
static unsigned write_count;

static uint32_t *
cell(uint64_t address)
{
	for (unsigned i = 0; i < cell_count; i++) {
		if (cells[i].address == address) {
			return &cells[i].value;
		}
	}
	if (cell_count == CELLS) {
		abort();
	}
	cells[cell_count].address = address;
	return &cells[cell_count++].value;
}

/* ---- the TX SoundWire master, where a scenario wants it: its link, its command FIFO and a device's registers - */

static uint32_t swr_at = 0x04230000u;   /* the made-up SoC's tx-swr (the Mi 9T's scenarios move it to where the Mi 9T has it) */
#define SWR             swr_at
static struct {
	bool modelled, answers, wrong_id, fifo_full, reads_unanswered;
	unsigned answer_after;                  /* an answer comes after that many looks at the FIFO's status */
	bool linked;
	uint32_t answer;                        /* the read FIFO's word, while one waits there */
	bool waiting;
	uint8_t device_reg[16][0x10000];        /* what each device's registers hold */
	uint8_t ever_set[16][0x10000];          /* every bit ever written into each */
	uint16_t stuck_reg;                     /* a register that keeps none of what is written (0: none) */
	unsigned status_reads, fifo_status_reads, fifo_reads, commands, slave_status_reads;
	uint8_t ids[32];                        /* the ids reads were sent with */
	unsigned id_count;
	struct { uint8_t device, id; uint16_t reg; uint8_t value; } log[1024];      /* every write, in order */
	unsigned log_count;
	bool bank_switches;                     /* a broadcast of SCP_FRAME_CTRL (0x60, 0x70) flips MCP_STATUS's bank bit, as the master does */
	/*
	 * The master's interrupts and its stuck command FIFO, as the phone showed them (logs/004355-run.log): a read of jam_reg gets no
	 * answer and a command error; from then on the FIFO takes no command (reads get no answer, writes do not reach the devices and
	 * pile up in the FIFO's count) until the driver flushes it (CMD_FIFO_CMD <- 1).
	 */
	uint32_t intr;                          /* INTERRUPT_STATUS: 0x400 after a broadcast, 0x80 after a command error */
	uint16_t jam_reg;                       /* a register whose read is not answered and jams the FIFO (0: none) */
	bool jammed, never_finishes, dies_at_switch;    /* dies_at_switch: after the bank switch no device answers a read */
	unsigned queued, flushes, jams;
	unsigned reads_of[0x10000];             /* reads sent, by register (any device) */
	unsigned broadcasts;                    /* commands with device 15 and command id 15 */
} swr;

static bool
swr_model_rd(uint64_t address, uint32_t *value)
{
	if (!swr.modelled || address < SWR || address >= SWR + 0x2000) {
		return false;
	}
	switch ((uint32_t)(address - SWR)) {
	case 0x0014:                            /* COMP_STATUS */
		swr.status_reads++;
		*value = swr.linked;
		return true;
	case 0x0200:                            /* INTERRUPT_STATUS */
		*value = swr.intr;
		return true;
	case 0x030c:                            /* CMD_FIFO_STATUS: [12:8] commands queued, [20:16] answers waiting */
		swr.fifo_status_reads++;
		if (swr.answer_after > 0) {
			swr.answer_after--;
		}
		*value = (swr.fifo_full ? 16u << 8 : (swr.queued & 0x1f) << 8) | (swr.waiting && swr.answer_after == 0 ? 1u << 16 : 0);
		return true;
	case 0x0318:                            /* CMD_FIFO_RD_FIFO */
		swr.fifo_reads++;
		*value = swr.answer;
		swr.waiting = false;
		return true;
	}
	return false;
}

static void
swr_model_wr(uint64_t address, uint32_t value)
{
	uint8_t device = value >> 20 & 0xf, id = value >> 16 & 0xf;
	uint16_t reg = (uint16_t)value;

	if (!swr.modelled || address < SWR || address >= SWR + 0x2000) {
		return;
	}
	switch ((uint32_t)(address - SWR)) {
	case 0x0004:                            /* COMP_CFG: 3, on; the link comes up if anybody is on the bus */
		swr.linked = value == 3 && swr.answers;
		break;
	case 0x0208:                            /* INTERRUPT_CLEAR */
		swr.intr &= ~value;
		break;
	case 0x0308:                            /* CMD_FIFO_CMD: bit 0 flushes the FIFO (and ends the jam) */
		if (value & 1) {
			swr.flushes++;
			swr.jammed = false;
			swr.queued = 0;
		}
		break;
	case 0x0300:                            /* CMD_FIFO_WR_CMD */
		swr.commands++;
		if (swr.jammed) {
			swr.queued++;
			break;
		}
		if (device == 0xf && id == 0xf) {
			swr.broadcasts++;
			if (!swr.never_finishes) {
				swr.intr |= 0x400;
			}
		}
		if (reg != swr.stuck_reg || reg == 0) {
			swr.device_reg[device][reg] = (uint8_t)(value >> 24);
		}
		swr.ever_set[device][reg] |= (uint8_t)(value >> 24);
		if (swr.log_count < sizeof(swr.log) / sizeof(swr.log[0])) {
			swr.log[swr.log_count].device = device;
			swr.log[swr.log_count].id = id;
			swr.log[swr.log_count].reg = reg;
			swr.log[swr.log_count++].value = (uint8_t)(value >> 24);
		}
		if (swr.bank_switches && device == 0xf && id == 0xf && (reg == 0x60 || reg == 0x70)) {
			*cell(SWR + 0x104c) ^= 1;
			if (swr.dies_at_switch) {
				swr.reads_unanswered = true;
			}
		}
		break;
	case 0x0304:                            /* CMD_FIFO_RD_CMD */
		swr.commands++;
		swr.reads_of[reg]++;
		if (swr.id_count < 32) {
			swr.ids[swr.id_count++] = id;
		}
		if (swr.jammed) {
			swr.queued++;
			break;
		}
		if (swr.jam_reg != 0 && reg == swr.jam_reg) {
			swr.jammed = true;
			swr.jams++;
			swr.queued = 1;
			swr.intr |= 0x80;
			break;
		}
		if (swr.answers && !swr.reads_unanswered) {
			swr.answer = swr.device_reg[device][reg] | (uint32_t)(swr.wrong_id ? (id + 1) & 0xf : id) << 8;
			swr.waiting = true;
		}
		break;
	}
}

/*
 * What the driver mapped (ml_io_map's phys and size, kept): a register read or written outside every mapping is a
 * fault on the phone (the size it asked for is all the kernel maps), and fails the scenario here.
 */
static struct { vm_offset_t phys; vm_size_t size; } maps[64];
static unsigned map_count;

static void
mapped_or_die(vm_offset_t address)
{
	for (unsigned i = 0; i < map_count; i++) {
		if (address >= maps[i].phys && address + 4 <= maps[i].phys + maps[i].size) {
			return;
		}
	}
	fprintf(stderr, "FAIL: a register at %#lx, outside every mapping the driver asked for\n", (unsigned long)address);
	abort();
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	mapped_or_die(address);

	swr.slave_status_reads += address == SWR + 0x1090;     /* (MCP_SLV_STATUS, modelled or not) */
	return swr_model_rd(address, &value) ? value : *cell(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	mapped_or_die(address);
	swr_model_wr(address, value);
	*cell(address) = value;
	if (write_count < CELLS) {
		writes[write_count++] = address;
	}
}

static unsigned
written(uint64_t address)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count; i++) {
		n += writes[i] == address;
	}
	return n;
}

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size)
{
	if (map_count < sizeof(maps) / sizeof(maps[0])) {
		maps[map_count].phys = phys;
		maps[map_count].size = size;
		map_count++;
	}
	return phys;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#define get mic_get
#include "board/mic.c"
#undef get
#undef printf

/* ---- the audio DSP: answers as a scenario tells it to, and what it was asked -------------------------- */

enum dsp_answer { DSP_SILENT, DSP_RESULT, DSP_OWN_ANSWER, DSP_ANOTHER_RESULT };
static struct { bool put; enum dsp_answer how; uint32_t status, word; } dsp_script[64];
static bool dsp_smart;                  /* answers by what is asked, as the DSP does: the votes, the map, the device path, the rest done */
static unsigned dsp_asked;
static struct { uint32_t opcode, words[16]; } dsp_heard[64];
static struct { uint32_t opcode; unsigned count; } dsp_tally[32];   /* how many times each command was asked (the log above wraps) */
static bool dsp_feed;                   /* the DSP gives back the periods it is asked to read, with a tone in them */
static uint32_t feed_queue[256];
static volatile unsigned feed_in, feed_out;

/* the next command's answer: as the scenario put it, or "done" when it put none */
static void
dsp_will(enum dsp_answer how, uint32_t status, uint32_t word)
{
	static unsigned put;

	dsp_script[put].put = true;
	dsp_script[put].how = how;
	dsp_script[put].status = status;
	dsp_script[put].word = word;
	put++;
}

bool
hakios_adsp_apr(uint8_t service __unused, uint16_t port __unused, uint32_t token, uint32_t opcode,
    const void *payload, uint32_t length, uint32_t wait_ms __unused, struct hakios_apr_answer *answer)
{
	unsigned n = dsp_asked++ % 64;

	for (unsigned i = 0; i < 32; i++) {
		if (dsp_tally[i].opcode == opcode || dsp_tally[i].count == 0) {
			dsp_tally[i].opcode = opcode;
			dsp_tally[i].count++;
			break;
		}
	}
	dsp_heard[n].opcode = opcode;
	memset(dsp_heard[n].words, 0, sizeof(dsp_heard[n].words));
	if (payload != NULL) {
		memcpy(dsp_heard[n].words, payload, length < sizeof(dsp_heard[n].words) ? length : sizeof(dsp_heard[n].words));
	}
	if (answer == NULL) {
		if (dsp_feed && opcode == ASM_DATA_CMD_READ_V2) {
			feed_queue[feed_in % 256] = token;
			__atomic_store_n(&feed_in, feed_in + 1, __ATOMIC_RELEASE);
		}
		/* (a command not waited for, a read: sent, or not when the scenario says the DSP is silent) */
		return !dsp_script[n].put || dsp_script[n].how != DSP_SILENT;
	}
	memset(answer, 0, sizeof(*answer));
	if (dsp_smart) {
		answer->opcode = APR_BASIC_RSP_RESULT;
		answer->length = 8;
		answer->words[0] = opcode;
		if (opcode == AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST) {
			answer->opcode = AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST;
			answer->length = 4;
			answer->words[0] = 31;
		} else if (opcode == ASM_CMD_SHARED_MEM_MAP_REGIONS) {
			answer->opcode = ASM_CMDRSP_SHARED_MEM_MAP_REGIONS;
			answer->length = 4;
			answer->words[0] = 0x77;
		} else if (opcode == ADM_CMD_DEVICE_OPEN_V5) {
			answer->opcode = ADM_CMDRSP_DEVICE_OPEN_V5;
			answer->words[0] = 0;
			answer->words[1] = 5;
		}
		return true;
	}
	switch (dsp_script[n].put ? dsp_script[n].how : DSP_RESULT) {
	case DSP_SILENT:
		return false;
	case DSP_RESULT:
	case DSP_ANOTHER_RESULT:
		answer->opcode = APR_BASIC_RSP_RESULT;
		answer->length = 8;
		answer->words[0] = dsp_script[n].how == DSP_ANOTHER_RESULT ? opcode + 1 : opcode;
		answer->words[1] = dsp_script[n].status;
		return true;
	case DSP_OWN_ANSWER:
		answer->opcode = opcode + 1;    /* (the vote's answer is the request's opcode and one) */
		answer->length = 4;
		answer->words[0] = dsp_script[n].word;
		return true;
	}
	return false;
}
void hakios_adsp_apr_events_second(hakios_apr_events_t handler __unused) { }

/* the memory the DSP sees, where a scenario gives it (none otherwise) */
static uint8_t dsp_memory[MIC_PERIODS * 4096];
static bool dsp_memory_there;

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	if (!dsp_memory_there) {
		return false;
	}
	*memory = (uintptr_t)dsp_memory;
	*dsp_address = 0x9e000000u;
	*bytes = sizeof(dsp_memory);
	return true;
}
void hakios_audio_dsp_memory_put(void) { }
bool hakios_audio_recording_mic(void) { return false; }
void hakios_audio_record_fed(const int16_t *frames __unused, uint32_t count __unused) { }
void hakios_haptic_pretend(uint32_t peak __unused) { }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited_ = 0; !(cond) && waited_ < (ms); waited_ += 5) { usleep(5000); } } while (0)

/* how many times the DSP was asked this command, in all */
static unsigned
asked(uint32_t opcode)
{
	for (unsigned i = 0; i < 32; i++) {
		if (dsp_tally[i].opcode == opcode && dsp_tally[i].count > 0) {
			return dsp_tally[i].count;
		}
	}
	return 0;
}

/* how many of the commands from the one numbered `from' on (of the last 64) were this one */
static unsigned
asked_since(unsigned from, uint32_t opcode)
{
	unsigned n = 0;

	for (unsigned i = from; i < dsp_asked; i++) {
		n += dsp_heard[i % 64].opcode == opcode;
	}
	return n;
}

/* the made-up SoC's (workbench/devices/phone-keys/soc.dtsi) */
#define LPI             0x043c0000u
#define LPI_SLEW        0x0455a000u
#define HCTL_REGISTER   0x042a90b0u

/* ---- scenarios ---------------------------------------------------------------------------------------- */

/* the SoundWire pins set up are the SoC file's, their slew fields its, and no other of the subsystem's pins */
static void
the_socs_pins(void)
{
	static const unsigned pins[] = { 3, 4, 5 }, fields[] = { 8, 10, 12 };

	blocks_from_board();
	*cell(LPI_SLEW) = 0xffffffff;
	CHECK(pins_on(), "set up: %s", log_text);
	for (unsigned pin = 0; pin < 16; pin++) {
		bool ours = pin >= 3 && pin <= 5;

		CHECK(written(LPI + 0x1000 * pin) == ours && written(LPI + 0x1000 * pin + 4) == ours, "pin %u: %u, %u", pin,
		    written(LPI + 0x1000 * pin), written(LPI + 0x1000 * pin + 4));
	}
	for (unsigned i = 0; i < 3; i++) {
		CHECK((*cell(LPI + 0x1000 * pins[i]) >> 2 & 0xf) == 1, "pin %u's function: %#x", pins[i], *cell(LPI + 0x1000 * pins[i]));
		CHECK((*cell(LPI_SLEW) >> fields[i] & 3) == 1, "pin %u's slew field at bit %u: %#x", pins[i], fields[i], *cell(LPI_SLEW));
	}
	CHECK((*cell(LPI_SLEW) & ~(0x3fu << 8)) == ~(0x3fu << 8), "no other slew field changed: %#x", *cell(LPI_SLEW));
	pins_restore();
	CHECK(*cell(LPI_SLEW) == 0xffffffff, "put back as found: %#x", *cell(LPI_SLEW));
}

/* the hardware control register is the one tx-swr-hctl names: its bit 1 cleared, and put back as found */
static void
the_socs_hctl(void)
{
	blocks_from_board();
	*cell(HCTL_REGISTER) = 0x3;
	(void)master_on();              /* (no link comes up: nothing answers on the bus) */
	CHECK(written(HCTL_REGISTER) == 1 && *cell(HCTL_REGISTER) == 0x1, "bit 1 cleared there: %u writes, %#x",
	    written(HCTL_REGISTER), *cell(HCTL_REGISTER));
	CHECK(written(HCTL_REGISTER & ~0xfffu) == 0 && written(HCTL_REGISTER - 0xb0 + 0xa8) == 0, "not at the page's start, "
	    "nor where an SM7325 has it");
	master_off();
	CHECK(written(HCTL_REGISTER) == 2 && *cell(HCTL_REGISTER) == 0x3, "put back as found: %#x", *cell(HCTL_REGISTER));
}

/* ---- the DSP's answers to the driver's commands ------------------------------------------------------- */

/* "done", a refusal by name (and by none, past the names known), no answer, an answer to something else */
static void
the_dsps_answers(void)
{
	dsp_will(DSP_RESULT, 0, 0);
	CHECK(command("a command", APR_SVC_AFE, 0x100, NULL, 0, 0, NULL), "done is done");
	CHECK(strstr(log_text, "mic: a command: done") != NULL, "said: %s", log_text);
	dsp_will(DSP_RESULT, 2, 0);
	CHECK(!command("a refused one", APR_SVC_AFE, 0x101, NULL, 0, 0, NULL) &&
	    strstr(log_text, "a refused one: REFUSED: bad parameter") != NULL, "refused, by name: %s", log_text);
	dsp_will(DSP_RESULT, 20, 0);
	CHECK(!command("the last name", APR_SVC_AFE, 0x102, NULL, 0, 0, NULL) &&
	    strstr(log_text, "the last name: REFUSED: not there") != NULL, "the last of the names: %s", log_text);
	dsp_will(DSP_RESULT, 21, 0);
	CHECK(!command("past the names", APR_SVC_AFE, 0x103, NULL, 0, 0, NULL) &&
	    strstr(log_text, "past the names: REFUSED: an error this does not know") != NULL, "past them: %s", log_text);
	dsp_will(DSP_SILENT, 0, 0);
	CHECK(!command("unanswered", APR_SVC_AFE, 0x104, NULL, 0, 0, NULL) &&
	    strstr(log_text, "unanswered (opcode 0x104): NO ANSWER") != NULL, "no answer: %s", log_text);
	dsp_will(DSP_ANOTHER_RESULT, 0, 0);
	CHECK(!command("answered for another", APR_SVC_AFE, 0x105, NULL, 0, 0, NULL) &&
	    strstr(log_text, "answered for another: an answer not expected") != NULL, "a result for another command: %s", log_text);
}

/* a command whose answer is its own: that answer, not a result, even a good one; and not another's */
static void
an_answer_of_its_own(void)
{
	struct hakios_apr_answer answer;

	dsp_will(DSP_OWN_ANSWER, 0, 7);
	CHECK(command("asked", APR_SVC_AFE, 0x200, NULL, 0, 0x201, &answer) && answer.words[0] == 7, "its answer");
	dsp_will(DSP_RESULT, 0, 0);
	CHECK(!command("asked again", APR_SVC_AFE, 0x200, NULL, 0, 0x201, &answer), "a good result is not the answer asked for");
	dsp_will(DSP_OWN_ANSWER, 0, 7);
	CHECK(!command("asked another", APR_SVC_AFE, 0x200, NULL, 0, 0x300, &answer), "nor another command's answer");
	dsp_will(DSP_OWN_ANSWER, 0, 7);
	CHECK(!command("answered unasked", APR_SVC_AFE, 0x200, NULL, 0, 0, &answer), "nor an answer to a command that waits for none");
}

/* the two votes, the handle each is given and given back with; the second not asked for once the first is refused */
static void
the_votes(void)
{
	dsp_will(DSP_OWN_ANSWER, 0, 11);
	dsp_will(DSP_OWN_ANSWER, 0, 12);
	CHECK(clocks_on(), "on: %s", log_text);
	CHECK(dsp_asked == 4 && dsp_heard[0].opcode == AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST && dsp_heard[0].words[0] == 3 &&
	    dsp_heard[1].words[0] == 4 && dsp_heard[2].opcode == AFE_SVC_CMD_SET_PARAM, "the votes, then the clocks: %u asked",
	    dsp_asked);
	clocks_off();
	CHECK(dsp_asked == 8, "two clocks off and two votes given back: %u", dsp_asked);
	CHECK(dsp_heard[6].opcode == AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST && dsp_heard[6].words[0] == 4 &&
	    dsp_heard[6].words[1] == 12 && dsp_heard[7].words[0] == 3 && dsp_heard[7].words[1] == 11,
	    "each block's, with its handle: %u %u, %u %u", dsp_heard[6].words[0], dsp_heard[6].words[1], dsp_heard[7].words[0],
	    dsp_heard[7].words[1]);
	clocks_off();
	CHECK(dsp_asked == 8, "off again: nothing more (%u)", dsp_asked);
}

static void
the_first_vote_refused(void)
{
	dsp_will(DSP_RESULT, 3, 0);
	CHECK(!clocks_on(), "not on");
	CHECK(dsp_asked == 1, "the second vote not asked for: %u", dsp_asked);
	clocks_off();
	CHECK(dsp_asked == 1, "nothing to give back: %u", dsp_asked);
}

/* ---- the SoundWire master -------------------------------------------------------------------------------- */

/* the link comes up: the frame is 50 rows and 2 columns at 48 frames a sync, the FIFO's retries and its flag set */
static void
the_link_up(void)
{
	blocks_from_board();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on: %s", log_text);
	CHECK(*cell(SWR + 0x101c) == (1u << 3 | 47u << 16), "MCP_FRAME_CTRL_BANK0: %#x", *cell(SWR + 0x101c));
	CHECK((*cell(SWR + 0x1048) & 0x3e0000) == 0x3e0000, "31 pings: %#x", *cell(SWR + 0x1048));
	CHECK(*cell(SWR + 0x0314) == 0x80000003, "CMD_FIFO_CFG: %#x", *cell(SWR + 0x0314));
	CHECK(written(SWR + 0x0008) == 2, "reset twice, as Android does: %u", written(SWR + 0x0008));
	CHECK(strstr(log_text, "the SoundWire link IS UP") != NULL, "said");
	master_off();
	CHECK(*cell(SWR + 0x0004) == 0 && *cell(SWR + 0x0204) == 0 && written(SWR + 0x0008) == 3, "off, interrupts off, reset");
}

/* nobody on the bus: a hundred looks, about 50 ms, and no more */
static void
the_link_down(void)
{
	blocks_from_board();
	swr.modelled = true;
	CHECK(!master_on(), "not on");
	CHECK(swr.status_reads == 101, "COMP_STATUS read %u times (a hundred looks and once to say it)", swr.status_reads);
	CHECK(strstr(log_text, "the SoundWire link DID NOT COME UP") != NULL, "said: %s", log_text);
	CHECK(written(SWR + 0x0314) == 1, "the FIFO's flag not set on a link that is not there");
}

/* a register of a device read over the bus, each read with the next id, 1 to 14 and then 1 again (0 is left out: an empty read FIFO reads 0) */
static void
reads_over_the_bus(void)
{
	uint8_t value = 0;

	blocks_from_board();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on");
	swr.device_reg[2][0x41] = 0x5a;
	for (unsigned i = 0; i < 17; i++) {
		CHECK(swr_read(2, 0x41, &value) && value == 0x5a, "read %u: %#x", i, value);
	}
	for (unsigned i = 0; i < 17; i++) {
		CHECK(swr.ids[i] == i % 14 + 1, "read %u went with id %u", i, swr.ids[i]);
	}
	CHECK(swr_write(2, 0x41, 0x33, 0) && swr.device_reg[2][0x41] == 0x33, "a write: %#x", swr.device_reg[2][0x41]);
}

/* an answer with another read's id is not this read's: four of them, and it is said */
static void
an_answer_for_another_read(void)
{
	uint8_t value = 0;

	blocks_from_board();
	swr.modelled = swr.answers = swr.wrong_id = true;
	CHECK(master_on(), "on");
	CHECK(!swr_read(2, 0x41, &value), "no value");
	CHECK(swr.fifo_reads == 4, "the read FIFO looked at %u times", swr.fifo_reads);
	CHECK(strstr(log_text, "device 2 register 0x41: no answer") != NULL, "said: %s", log_text);
}

/* an answer a while after the read: waited for, and the read FIFO looked at once, when it is there */
static void
an_answer_a_while_after(void)
{
	uint8_t value = 0;

	blocks_from_board();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on");
	swr.device_reg[2][0x41] = 0x5a;
	swr.answer_after = 5;
	swr.fifo_status_reads = 0;
	CHECK(swr_read(2, 0x41, &value) && value == 0x5a, "read: %#x", value);
	CHECK(swr.fifo_reads == 1 && swr.fifo_status_reads == 5, "the FIFO read %u times, its status %u", swr.fifo_reads,
	    swr.fifo_status_reads);
}

/* no answer at all: twenty looks at the FIFO's status for each of four tries, then it is said; the FIFO flushed at the third try (the
 * command given again, as swrm_cmd_fifo_rd_cmd() does) and once more when the read is given up */
static void
no_answer_at_all(void)
{
	uint8_t value = 0;

	blocks_from_board();
	swr.modelled = swr.answers = swr.reads_unanswered = true;
	CHECK(master_on(), "on");
	swr.fifo_status_reads = 0;
	CHECK(!swr_read(2, 0x41, &value), "no value");
	/* (the status once for each flush and once to say it) */
	CHECK(swr.fifo_status_reads == 4 * 20 + 3 && swr.fifo_reads == 4, "the status looked at %u times, the FIFO %u",
	    swr.fifo_status_reads, swr.fifo_reads);
	CHECK(swr.flushes == 2 && swr.commands == 2 && swr_flushes == 2, "flushed %u times, %u commands", swr.flushes, swr.commands);
	CHECK(strstr(log_text, "no answer (fifo") != NULL && strstr(log_text, "the command FIFO flushed (a read not answered)") != NULL, "said: %s", log_text);
}

/* a full command FIFO is waited for, twenty looks, and the command written then */
static void
a_full_fifo(void)
{
	blocks_from_board();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on");
	swr.fifo_full = true;
	swr.fifo_status_reads = 0;
	CHECK(swr_write(2, 0x41, 0x33, 0), "written");
	CHECK(swr.fifo_status_reads == 20 && swr.commands == 1, "%u looks, %u commands", swr.fifo_status_reads, swr.commands);
}

/* ---- the codec, on the bus ------------------------------------------------------------------------------- */

#define CODEC_ID        0x000d01170223ull       /* the WCD938x's TX device */

/* what the master's enumerator says is device d: its ID, and its status (0 gone, 1 attached, 2 alert) */
static void
enumerated(uint8_t d, uint64_t id, uint32_t status)
{
	*cell(SWR + 0x0530 + 8 * d) = (uint32_t)id;
	*cell(SWR + 0x0534 + 8 * d) = (uint32_t)(id >> 32);
	*cell(SWR + 0x1090) = (*cell(SWR + 0x1090) & ~(3u << 2 * d)) | status << 2 * d;
}

/* the codec's TX device among others on the bus: found by its ID, attached or asking for attention */
static void
the_codec_found(void)
{
	blocks_from_board();
	enumerated(1, 0x000d01170224ull, 1);            /* its RX device */
	enumerated(4, CODEC_ID, 1);
	CHECK(codec_wait() == 4, "device 4: %s", log_text);
	enumerated(4, CODEC_ID, 2);
	CHECK(codec_wait() == 4, "asking for attention, still found");
	enumerated(4, CODEC_ID, 0);
	enumerated(5, CODEC_ID | 0x1000000000000ull, 1);       /* (the ID's top bits are not the part's: 48 bits are) */
	CHECK(codec_wait() == 5, "by the 48 bits of its ID");
}

/* not on the bus: some 200 ms, then what the master has seen, the devices it has an ID of */
static void
the_codec_not_there(void)
{
	blocks_from_board();
	enumerated(1, 0x000d01170224ull, 1);
	enumerated(4, CODEC_ID, 0);                     /* (seen once, gone) */
	CHECK(codec_wait() == 0, "none");
	CHECK(swr.slave_status_reads == 200 * 11 + 1, "two hundred looks at each of the 11 devices, and once to say it: %u",
	    swr.slave_status_reads);
	CHECK(strstr(log_text, "did not show up") != NULL && strstr(log_text, "device 1: ID 0xd01170224") != NULL &&
	    strstr(log_text, "device 4: ID 0xd01170223") != NULL && strstr(log_text, "device 2:") == NULL, "said: %s", log_text);
}

/* the run ended (hakios_mic_dsp_down()) before the driver's thread took its lock: nothing is brought up after it */
static void
nothing_after_the_run_ends(void)
{
	thread_t thread;

	blocks_from_board();
	level = 2;
	running = true;
	hakios_mic_dsp_down();
	CHECK(kernel_thread_start(mic_thread, NULL, &thread) == KERN_SUCCESS, "started");
	for (int waited = 0; running && waited < 2000; waited += 5) {
		usleep(5000);
	}
	CHECK(!running, "the thread is done");
	CHECK(logged("mic: the run has ended: nothing brought up"), "said: %s", log_text);
	CHECK(write_count == 0, "nothing written: %u writes, the first at %#llx", write_count,
	    write_count ? (unsigned long long)writes[0] : 0ull);
}

/* a codec whose registers hold something else than what is wanted, set up as wcd938x_init_reg() sets one up */
static void
codec(void)
{
	blocks_from_board();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on");
	codec_device = 4;
	memset(swr.device_reg[4], 0xa5, sizeof(swr.device_reg[4]));
	swr.device_reg[4][0x34ce] = 0x05;               /* EFUSE_REG_30 */
}

static void
the_codec_set_up(void)
{
	static const struct { uint16_t reg; uint8_t mask, value; } wanted[] = {
		{ 0x3474, 0xff, 0x00 }, { 0x3475, 0xff, 0x00 }, { 0x3476, 0xff, 0x00 },         /* INTR_LEVEL_0..2 */
		{ 0x3022, 0x3f, 35 }, { 0x3023, 0x3f, 35 }, { 0x3025, 0x3f, 35 }, { 0x3026, 0x3f, 35 }, /* MICB1..4: 2750 mV */
		{ 0x3103, 0xce, 0xca },                         /* SLEEP_CTL: 0x80, 0x40, the efuse's 5 << 1 */
		{ 0x312a, 0x10, 0x00 }, { 0x3029, 0xf0, 0x80 }, /* LDORXTX_CONFIG, BIAS_VBG_FINE_ADJ */
		{ 0x3001, 0xc0, 0x80 },                         /* ANA_BIAS: 0x40 set and taken away again */
		{ 0x3132, 0xf0, 0x00 }, { 0x3140, 0x1f, 0x15 }, { 0x3141, 0x1f, 0x15 }, { 0x30dd, 0xc0, 0x80 },
		{ 0x345b, 0x02, 0x02 }, { 0x31e1, 0xff, 0x14 }, { 0x31df, 0x1f, 0x08 },
		{ 0x34d0, 0xff, 0x55 }, { 0x34d1, 0xff, 0x44 }, { 0x34d2, 0xff, 0x11 }, { 0x34d3, 0xff, 0x00 }, { 0x34d4, 0xff, 0x00 },
		{ 0x306b, 0xe0, 0xe0 }, { 0x306e, 0xe0, 0xe0 }, { 0x3071, 0xe0, 0xe0 }, { 0x3074, 0xe0, 0xe0 },
		{ 0x308f, 0x01, 0x00 }, { 0x30e2, 0xc0, 0x00 },
	};

	codec();
	CHECK(codec_init(), "set up: %s", log_text);
	for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		uint8_t now = swr.device_reg[4][wanted[i].reg];

		CHECK((now & wanted[i].mask) == wanted[i].value && (now & ~wanted[i].mask) == (0xa5 & ~wanted[i].mask),
		    "%#x: %#x, its bits %#x wanted %#x and the others left", wanted[i].reg, now, wanted[i].mask, wanted[i].value);
	}
	CHECK(strstr(log_text, "(efuse 30: 0x5)") != NULL, "the efuse said");
	CHECK(swr.ever_set[4][0x3001] & 0x40, "ANA_BIAS's 0x40 was set before it was taken away: %#x", swr.ever_set[4][0x3001]);
}

/* ... and from registers that hold nothing: every bit that is wanted set is written, not found there */
static void
the_codec_set_up_from_nothing(void)
{
	codec();
	memset(swr.device_reg[4], 0, sizeof(swr.device_reg[4]));
	swr.device_reg[4][0x34ce] = 0x05;
	CHECK(codec_init(), "set up: %s", log_text);
	CHECK(swr.device_reg[4][0x3103] == 0xca && swr.device_reg[4][0x3001] == 0x80 && swr.device_reg[4][0x3029] == 0x80,
	    "SLEEP_CTL %#x, ANA_BIAS %#x, BIAS_VBG_FINE_ADJ %#x", swr.device_reg[4][0x3103], swr.device_reg[4][0x3001],
	    swr.device_reg[4][0x3029]);
}

/* ADC1 on (mic bias 1 and the ADC's request), from registers that hold nothing: each of its bits there */
static void
adc1_turned_on(void)
{
	static const struct { uint16_t reg; uint8_t mask, value; } wanted[] = {
		{ WCD_CDC_DIG_CLK_CTL, 0xf0, 0xf0 }, { WCD_CDC_ANA_CLK_CTL, 0x18, 0x18 }, { WCD_CDC_ANA_TX_CLK_CTL, 0x01, 0x01 },
		{ WCD_MICB1_TEST_CTL_2, 0x01, 0x01 }, { WCD_MICB2_TEST_CTL_2, 0x01, 0x01 }, { WCD_MICB3_TEST_CTL_2, 0x01, 0x01 },
		{ WCD_MICB4_TEST_CTL_2, 0x01, 0x01 }, { WCD_ANA_MICB1, 0xc0, 0x40 }, { WCD_ANA_TX_CH1, 0x1f, 6 },
		{ WCD_CDC_REQ_CTL, 0x03, 0x02 }, { WCD_ANA_TX_CH2, 0x40, 0x00 }, { WCD_CDC_TX_ANA_MODE_0_1, 0x0f, 0x05 },
	};

	codec();
	memset(swr.device_reg[4], 0, sizeof(swr.device_reg[4]));
	CHECK(adc1_on(), "on: %s", log_text);
	for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		CHECK((swr.device_reg[4][wanted[i].reg] & wanted[i].mask) == wanted[i].value, "%#x: %#x, its bits %#x wanted %#x",
		    wanted[i].reg, swr.device_reg[4][wanted[i].reg], wanted[i].mask, wanted[i].value);
	}
	CHECK(swr.ever_set[4][WCD_ANA_TX_CH2] & 0x40, "the ADC's input held (HPF) before it is let go: %#x", swr.ever_set[4][WCD_ANA_TX_CH2]);
}

/* a register that holds what is wanted already is read, not written */
static void
the_codec_left_as_it_is(void)
{
	unsigned before;

	codec();
	swr.device_reg[4][0x3022] = 0xa3;               /* MICB1 at 2750 mV already */
	before = swr.commands;
	CHECK(codec_bits(0x3022, 0x3f, 35) && swr.commands == before + 1, "one read, no write: %u", swr.commands - before);
	CHECK(codec_bits(0x3022, 0x3f, 36) && swr.commands == before + 4 && swr.device_reg[4][0x3022] == 0xa4,
	    "then a read, a write and its read back: %u, %#x", swr.commands - before - 1, swr.device_reg[4][0x3022]);
}

/* a register that does not take what is written stops it there: nothing after it is written */
static void
the_codec_does_not_take_it(void)
{
	codec();
	swr.stuck_reg = 0x3023;                         /* MICB2 */
	CHECK(!codec_init(), "not set up");
	CHECK(strstr(log_text, "the codec's 0x3023 <- 0xa3, but it reads 0xa5: STOPPING HERE") != NULL, "said: %s", log_text);
	CHECK(swr.device_reg[4][0x3022] == 0xa3 && swr.device_reg[4][0x3025] == 0xa5 && swr.device_reg[4][0x3103] == 0xa5,
	    "MICB1 written, MICB3 and SLEEP_CTL not");
	CHECK(!codec_put(0x3474, 1, 0) && !codec_bits(0x3474, 1, 1), "nothing more, once stopped");
}

/* ---- the run's lines, said again at its end (hakios_mic_quiesce()) ------------------------------------- */

static unsigned
occurrences(const char *text)
{
	unsigned n = 0;

	for (const char *at = log_text; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

/* nothing said: nothing said again, not even that this is the run's lines */
static void
nothing_to_say_again(void)
{
	hakios_mic_quiesce();
	CHECK(log_text[0] == 0, "the log: \"%s\"", log_text);
}

/* every line again, after a "> ", each on a line of its own: one without its newline, or empty, gets one */
static void
the_run_said_again(void)
{
	say("mic: first\n");
	say("mic: no newline");
	say("%s", "");
	say("mic: last\n");
	hakios_mic_quiesce();
	CHECK(strstr(log_text, "mic: what happened in this run, again:\n> mic: first\n> mic: no newline\n> \n> mic: last\n") != NULL &&
	    strcmp(log_text + strlen(log_text) - strlen("> mic: last\n"), "> mic: last\n") == 0, "the log: \"%s\"", log_text);
}

/* more lines than are kept: the latest of them, oldest first */
static void
the_latest_lines_said_again(void)
{
	char last[32];

	for (unsigned i = 0; i < KEPT_LINES + 50; i++) {
		say("mic: line %u\n", i);
	}
	hakios_mic_quiesce();
	snprintf(last, sizeof(last), "> mic: line %u\n", KEPT_LINES + 49);
	CHECK(occurrences("> mic: line ") == KEPT_LINES, "%u lines said again", occurrences("> mic: line "));
	CHECK(occurrences("> mic: line 49\n") == 0 && occurrences("again:\n> mic: line 50\n") == 1, "from the 51st on");
	CHECK(strcmp(log_text + strlen(log_text) - strlen(last), last) == 0, "to the last: %s", log_text + strlen(log_text) - 40);
}

/* ---- the ring Darwin's audio server reads (/dev/hakios-mic) ---- */

static int16_t heard[RING_FRAMES], got[RING_FRAMES];
static uint64_t put_so_far;

/* `count' more frames heard: each the number of the frame it is (mod 32768) */
static void
hear(uint32_t count)
{
	int16_t samples[1000];

	while (count > 0) {
		uint32_t n = count < 1000 ? count : 1000;

		for (uint32_t i = 0; i < n; i++) {
			samples[i] = (int16_t)((put_so_far + i) & 0x7fff);
		}
		ring_put(samples, n);
		put_so_far += n;
		count -= n;
	}
}

/* what a read of `frames' gives, in frames; whether they run on one from the other from `first' */
static uint32_t
read_frames(uint32_t frames, int first, bool *in_order)
{
	struct uio uio = { .base = (char *)got, .resid = frames * 2, .to_kernel = false };
	uint32_t n;

	mic_dev_read(0, &uio, 0);
	n = (uint32_t)(frames * 2 - uio.resid) / 2;
	*in_order = true;
	for (uint32_t i = 0; i < n; i++) {
		*in_order &= got[i] == (int16_t)((first + (int)i) & 0x7fff);
	}
	return n;
}

/*
 * Nothing is given until 40 ms are there; then what has come, in order, the reader kept 40 ms behind; a read
 * that finds too little takes it all and waits for 40 ms again; more than 100 ms waiting, and the oldest
 * is skipped; frames run on across the ring's end.
 */
static void
the_ring_darwin_reads(void)
{
	uint64_t skipped;
	bool in_order;

	ring = heard;
	hear(1000);
	CHECK(read_frames(480, 0, &in_order) == 0, "nothing before 40 ms are there");
	hear(1000);
	CHECK(read_frames(480, 0, &in_order) == 480 && in_order, "then from the first frame, in order");
	CHECK(read_frames(0, 0, &in_order) == 0, "a read of nothing is nothing");
	CHECK(read_frames(2000, 480, &in_order) == 1520 && in_order && ring_dry == 1, "too little: all of it, once dry (%llu)",
	    (unsigned long long)ring_dry);
	hear(1000);
	CHECK(read_frames(480, 2000, &in_order) == 0, "and nothing again until 40 ms are there");
	hear(5000);
	CHECK(read_frames(480, 8000 - RING_KEEP, &in_order) == 480 && in_order && ring_skipped == 6000 - RING_KEEP,
	    "more than 100 ms waiting: the oldest skipped, the reader 40 ms behind (%llu skipped)", (unsigned long long)ring_skipped);
	hear(16384 - 8000 + 1000);      /* (frames 15464 to 17383 waiting: across the ring's end) */
	CHECK(read_frames(RING_KEEP, 17384 - RING_KEEP, &in_order) == RING_KEEP && in_order, "across the ring's end, in order");
	CHECK(ring_dry == 1, "a read of just what was there did not run dry (%llu)", (unsigned long long)ring_dry);
	skipped = ring_skipped;
	hear(RING_MOST);
	CHECK(read_frames(480, 17384, &in_order) == 480 && in_order && ring_skipped == skipped,
	    "100 ms waiting, and not more: nothing skipped (%llu)", (unsigned long long)(ring_skipped - skipped));
}

/* ---- the digital codec: which bolero, and the decimator ------------------------------------------------- */

#define VA_AT   0x3370000u              /* (the VA and TX macros of the model: memory, wherever they are) */
#define TX_AT   0x3220000u

static void
macros(uint32_t id0, uint32_t id1, uint32_t cfg0)
{
	va_macro.phys = VA_AT;
	tx_macro.phys = TX_AT;
	*cell(VA_AT + VA_CORE_ID_0) = id0;
	*cell(VA_AT + VA_CORE_ID_1) = id1;
	for (unsigned i = 0; i < 3; i++) {
		*cell(VA_AT + VA_SWR_MIC_CTL0 + 4 * i) = 0x11;
	}
	*cell(TX_AT + TX1_PATH_CFG0) = cfg0;
}

static uint32_t
at(uint64_t address)
{
	return *cell(address);
}

/* bolero 2.1 (its ID 02 0E): the SoundWire mics' clock dividers are the VA macro's, as va_macro_init() sets them,
 * and nothing of them is the TX macro's */
static void
bolero_2_1(void)
{
	macros(0x02, 0x0e, 0x00);
	CHECK(bolero_look() && strstr(log_text, "the digital codec is bolero 2.1") != NULL, "taken: %s", log_text);
	for (unsigned i = 0; i < 3; i++) {
		CHECK((at(VA_AT + VA_SWR_MIC_CTL0 + 4 * i) & 0xee) == 0xcc && found_va_mic[i] == 0x11, "SWR_MIC_CTL%u: %#x, found %#x", i,
		    at(VA_AT + VA_SWR_MIC_CTL0 + 4 * i), found_va_mic[i]);
	}
	CHECK(va_mic_taken, "to be put back");
	CHECK(dec1_on(), "the decimator on: %s", log_text);
	CHECK(written(TX_AT + TX_TOP_CSR_SWR_CTRL) == 0 && written(TX_AT + TX_SWR_MIC0_CTL) == 0, "no clocks in the TX macro");
	CHECK((at(TX_AT + TX_ADC_MUX1_CFG0) & 0x0f) == 1, "SWR_MIC0 into it (mic_input=1): %#x", at(TX_AT + TX_ADC_MUX1_CFG0));
}

/* bolero 2.0 (01 0F): nothing in the VA macro, the clocks in the TX macro once the decimator is on */
static void
bolero_2_0(void)
{
	macros(0x01, 0x0f, 0x00);
	CHECK(bolero_look() && strstr(log_text, "the digital codec is bolero 2.0") != NULL, "taken: %s", log_text);
	CHECK(written(VA_AT + VA_SWR_MIC_CTL0) == 0 && !va_mic_taken, "nothing in the VA macro");
	CHECK(dec1_on(), "the decimator on: %s", log_text);
	CHECK((at(TX_AT + TX_TOP_CSR_SWR_CTRL) & 1) && (at(TX_AT + TX_SWR_MIC0_CTL) & 0x0e) == 0x0c &&
	    (at(TX_AT + TX_SWR_MIC1_CTL) & 0x0e) == 0x0c, "the TX macro's clocks: %#x %#x", at(TX_AT + TX_TOP_CSR_SWR_CTRL),
	    at(TX_AT + TX_SWR_MIC0_CTL));
}

/* an ID of neither, or half of one: not taken, said, nothing written */
static void
bolero_unknown(void)
{
	static const uint32_t ids[][2] = { { 0x03, 0x0e }, { 0x01, 0x0e }, { 0x02, 0x0f }, { 0x00, 0x00 } };

	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		macros(ids[i][0], ids[i][1], 0x00);
		CHECK(!bolero_look(), "%02x %02x: not taken", ids[i][0], ids[i][1]);
	}
	CHECK(strstr(log_text, "the digital codec is bolero OF AN UNKNOWN VERSION") != NULL, "said: %s", log_text);
	CHECK(write_count == 0, "nothing written: %u", write_count);
}

/* the decimator's high-pass filter found elsewhere than at 150 Hz: put there while it settles, its gate opened and
 * closed, what it was kept to be put back */
static void
decimator_filter_moved(void)
{
	macros(0x02, 0x0e, 0x00);
	CHECK(bolero_look() && dec1_on(), "on: %s", log_text);
	CHECK((at(TX_AT + TX1_PATH_CFG0) & 0x60) == 0x40 && hpf_cut_off == 0, "at 150 Hz, 0 kept: %#x", at(TX_AT + TX1_PATH_CFG0));
	CHECK(written(TX_AT + TX1_PATH_CFG0) == 3 && written(TX_AT + TX1_PATH_SEC2) == 2, "the filter set, its gate opened and closed: %u, %u",
	    written(TX_AT + TX1_PATH_CFG0), written(TX_AT + TX1_PATH_SEC2));
}

/* ... found at 150 Hz already: left there, the gate not touched */
static void
decimator_filter_in_place(void)
{
	macros(0x02, 0x0e, 0x40);
	CHECK(bolero_look() && dec1_on(), "on: %s", log_text);
	CHECK((at(TX_AT + TX1_PATH_CFG0) & 0x60) == 0x40 && hpf_cut_off == 2, "as it was: %#x", at(TX_AT + TX1_PATH_CFG0));
	CHECK(written(TX_AT + TX1_PATH_CFG0) == 2 && written(TX_AT + TX1_PATH_SEC2) == 0, "nothing more written: %u, %u",
	    written(TX_AT + TX1_PATH_CFG0), written(TX_AT + TX1_PATH_SEC2));
}

/* half a frame is nothing; one frame is one, and the next the next */
static void
reads_at_the_edges(void)
{
	struct uio half = { .base = (char *)got, .resid = 1, .to_kernel = false };
	bool in_order;

	ring = heard;
	hear(2000);
	mic_dev_read(0, &half, 0);
	CHECK(half.resid == 1, "one byte: nothing (%lld left)", (long long)half.resid);
	CHECK(read_frames(1, 0, &in_order) == 1 && in_order, "one frame: the first");
	CHECK(read_frames(1, 1, &in_order) == 1 && in_order, "and then the next");
}

/*
 * What the DSP says of the reads it was given (ASM_DATA_EVENT_READ_DONE_V2, or a result for one): taken only from the
 * recording's service, for a read's token and a period there is; a read done with an error, or said in fewer than its
 * 24 bytes, is counted as one; each marks its period ready.
 */
static void
the_dsps_read_events(void)
{
	uint32_t done[6] = { 0, 0x1000, 0, 7, 1920, 0 };
	uint32_t errors = read_errors, finished = reads_done;

	CHECK(!mic_events(APR_SVC_AFE, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | 1, done, 24), "another service's: not ours");
	CHECK(!mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, 1, done, 24), "a token that is not a read's: not ours");
	CHECK(!mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | MIC_PERIODS, done, 24),
	    "a period past the last: not ours (and nothing written past read_sizes)");
	CHECK(!mic_events(APR_SVC_ASM, 0, 0x12345, READ_TOKEN | 1, done, 24), "another event: not ours");
	CHECK(read_ready == 0 && reads_done == finished && read_errors == errors, "none of these counted");

	CHECK(mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | 3, done, 24), "a read done");
	CHECK(read_sizes[3] == 1920 && (read_ready & 1u << 3) && reads_done == finished + 1 && read_errors == errors,
	    "its size, its period ready, no error: %u", read_sizes[3]);
	CHECK(mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | (MIC_PERIODS - 1), done, 24) &&
	    read_sizes[MIC_PERIODS - 1] == 1920, "the last period");
	done[0] = 2;
	CHECK(mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | 4, done, 24) && read_errors == errors + 1,
	    "done with an error: counted");
	done[0] = 0;
	CHECK(mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | 5, done, 20) && read_errors == errors + 2 &&
	    read_sizes[5] == 0 && (read_ready & 1u << 5), "said short: an error, nothing in it, ready all the same");
	read_sizes[6] = 99;
	CHECK(mic_events(APR_SVC_ASM, 0, APR_BASIC_RSP_RESULT, READ_TOKEN | 6, done, 8) && read_errors == errors + 3 &&
	    read_sizes[6] == 0 && (read_ready & 1u << 6), "a result for a read: it was refused, the period ready and empty");
}

/* ---- what is given back when the DSP does not answer -------------------------------------------------- */

/* a start of the port the DSP did not answer: it may have started, and it is stopped with the rest */
static void
an_unanswered_start_stopped(void)
{
	dsp_will(DSP_RESULT, 0, 0);     /* the port's format */
	dsp_will(DSP_SILENT, 0, 0);     /* its start */
	dsp_port_on();
	dsp_off();
	CHECK(asked_since(2, AFE_PORT_CMD_DEVICE_STOP) == 1, "stopped: %u commands, %u of them a stop", dsp_asked,
	    asked_since(2, AFE_PORT_CMD_DEVICE_STOP));
}

/* a clock the DSP did not answer for: turned off with the rest, and the votes given back */
static void
an_unanswered_clock_turned_off(void)
{
	unsigned from;

	dsp_will(DSP_OWN_ANSWER, 0, 11);
	dsp_will(DSP_OWN_ANSWER, 0, 12);
	dsp_will(DSP_SILENT, 0, 0);     /* the core clock, on */
	for (int i = 0; i < 3; i++) {
		dsp_will(DSP_RESULT, 0, 0);     /* (its off, the votes given back) */
	}
	clocks_on();
	from = dsp_asked;
	clocks_off();
	CHECK(asked_since(from, AFE_SVC_CMD_SET_PARAM) == 1 && asked_since(from, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 2,
	    "the core clock off, the votes given back: %u clocks, %u votes", asked_since(from, AFE_SVC_CMD_SET_PARAM),
	    asked_since(from, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST));
	dsp_will(DSP_OWN_ANSWER, 0, 11);
	dsp_will(DSP_OWN_ANSWER, 0, 12);
	dsp_will(DSP_RESULT, 0, 0);     /* the core clock, on */
	dsp_will(DSP_SILENT, 0, 0);     /* the NPL clock, on */
	clocks_on();
	from = dsp_asked;
	clocks_off();
	CHECK(asked_since(from, AFE_SVC_CMD_SET_PARAM) == 2, "both clocks off: %u", asked_since(from, AFE_SVC_CMD_SET_PARAM));
}

/* a stream the DSP did not answer the open of: closed; and said so, not with what an earlier command was answered */
static void
an_unanswered_stream_closed(void)
{
	unsigned from;

	dsp_memory_there = true;
	dsp_will(DSP_OWN_ANSWER, 0, 0x77);      /* our memory mapped: its handle */
	dsp_will(DSP_SILENT, 0, 0);             /* the stream's open */
	dsp_path_on();
	CHECK(logged("mic: the stream, opened for reading: NO ANSWER") && !logged("0x10d93"), "said: %s", log_text);
	from = dsp_asked;
	dsp_off();
	CHECK(asked_since(from, ASM_STREAM_CMD_CLOSE) == 1 && asked_since(from, ASM_CMD_SHARED_MEM_UNMAP_REGIONS) == 1,
	    "closed and unmapped: %u, %u", asked_since(from, ASM_STREAM_CMD_CLOSE), asked_since(from, ASM_CMD_SHARED_MEM_UNMAP_REGIONS));
}

/*
 * Our memory's map and a device path the DSP did not answer: what it may hold cannot be given back without the
 * answer's handle, and it is said that the microphone stays off
 */
static void
unanswered_handles_said(void)
{
	unsigned from;

	dsp_memory_there = true;
	dsp_will(DSP_SILENT, 0, 0);             /* the map */
	dsp_path_on();
	CHECK(logged("our periods for the microphone, mapped for the DSP: NO ANSWER; if the DSP did it") &&
	    logged("stays off until the run ends"), "said: %s", log_text);
	from = dsp_asked;
	dsp_off();
	CHECK(dsp_asked == from, "nothing to unmap without the handle: %u commands", dsp_asked - from);
	dsp_will(DSP_OWN_ANSWER, 0, 0x77);      /* the map */
	dsp_will(DSP_RESULT, 0, 0);             /* the stream's open */
	dsp_will(DSP_RESULT, 0, 0);             /* its format */
	dsp_will(DSP_SILENT, 0, 0);             /* the device path's open */
	dsp_path_on();
	CHECK(logged("a device path from the port: NO ANSWER; if the DSP did it"), "said: %s", log_text);
	from = dsp_asked;
	dsp_off();
	CHECK(asked_since(from, ASM_STREAM_CMD_CLOSE) == 1 && asked_since(from, ADM_CMD_DEVICE_CLOSE_V5) == 0,
	    "the stream closed, no path without its handle: %u, %u", asked_since(from, ASM_STREAM_CMD_CLOSE),
	    asked_since(from, ADM_CMD_DEVICE_CLOSE_V5));
}

/* ---- mic=4: bring-ups that fail ---------------------------------------------------------------------------- */

/* the driver's thread at mic=4, Darwin's audio server with the device open */
static void
darwin_records(void)
{
	thread_t thread;

	blocks_from_board();
	level = 4;
	running = true;
	darwin_wants = 1;
	CHECK(kernel_thread_start(mic_thread, NULL, &thread) == KERN_SUCCESS, "started");
}

static void
the_run_ends(void)
{
	hakios_mic_dsp_down();
	EVENTUALLY(!running, 3000, "the thread is done");
}

/*
 * A bring-up that fails short of a write that does not read back (here the first vote not given): once while the
 * device stays open; again only once Darwin has closed and opened it, and not within a second; after the third, no more
 */
static void
darwins_bring_up_failed(void)
{
	darwin_records();
	usleep(300000);
	CHECK(dsp_asked == 1 && logged("mic: Darwin's recording 1 BROKE OFF"), "once while the device stays open: %u commands",
	    dsp_asked);
	darwin_wants = 0;
	usleep(200000);
	darwin_wants = 1;
	usleep(200000);
	CHECK(dsp_asked == 1, "closed and opened again: not again within a second (%u)", dsp_asked);
	EVENTUALLY(dsp_asked == 2, 2000, "and then again: %u", dsp_asked);
	darwin_wants = 0;
	usleep(200000);
	darwin_wants = 1;
	EVENTUALLY(!running, 3000, "after the third that broke off, no more: %u commands", dsp_asked);
	CHECK(dsp_asked == 3 && logged("three recordings broke off"), "%u commands: %s", dsp_asked, log_text);
	the_run_ends();
}

/* the first vote not answered: the DSP may hold it, and the microphone stays off for the rest of the run */
static void
darwins_vote_unanswered(void)
{
	dsp_will(DSP_SILENT, 0, 0);
	darwin_records();
	EVENTUALLY(!running, 2000, "no more after it: %u commands", dsp_asked);
	CHECK(dsp_asked == 1 && logged("NO ANSWER; if the DSP did it"), "%u commands: %s", dsp_asked, log_text);
	the_run_ends();
}

/* ---- a stream whose reads stop -------------------------------------------------------------------------- */

static volatile bool reads_go_on;
static volatile int after_the_first;    /* 0: nothing more comes back, 1: every read refused */

/* the DSP: the first period read, then nothing, or refusals */
static void *
the_dsps_reads(void *unused)
{
	uint32_t done[6] = { 0, 0, 0, 0, MIC_PERIOD_BYTES, 0 };
	unsigned p = 1;

	usleep(20000);
	mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, READ_TOKEN | 0, done, 24);
	while (reads_go_on) {
		usleep(3000);
		if (after_the_first == 1) {
			mic_events(APR_SVC_ASM, 0, APR_BASIC_RSP_RESULT, READ_TOKEN | (p++ % MIC_PERIODS), done, 8);
		}
	}
	return unused;
}

/* listened to for 4 s: how long it went on */
static uint64_t
listened_ms(void)
{
	static int16_t samples[MIC_PERIODS * 4096 / 2];
	pthread_t dsp;
	uint64_t began = mach_absolute_time(), ns;

	codec();
	mic_memory = (uintptr_t)samples;
	mic_secs = 4;
	reads_go_on = true;
	pthread_create(&dsp, NULL, the_dsps_reads, NULL);
	listen(false);
	reads_go_on = false;
	pthread_join(dsp, NULL);
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	return ns / NSEC_PER_MSEC;
}

/* the reads refused after the first: 1.5 s and it is stopped, and said */
static void
reads_refused_after_the_first(void)
{
	uint64_t ms;

	after_the_first = 1;
	ms = listened_ms();
	CHECK(ms >= 1500 && ms < 2500 && logged("mic: NOTHING HEARD in 1.5 s (1 reads came back, "), "%llu ms: %s",
	    (unsigned long long)ms, log_text);
}

/* the DSP stops answering the reads after the first: the same */
static void
reads_unanswered_after_the_first(void)
{
	uint64_t ms;

	after_the_first = 0;
	ms = listened_ms();
	CHECK(ms >= 1500 && ms < 2500 && logged("mic: NOTHING HEARD in 1.5 s (1 reads came back, 0 errors)"), "%llu ms: %s",
	    (unsigned long long)ms, log_text);
}

/* ---- the decimator, and the ring Darwin reads: put back, taken back -------------------------------------- */

/* a recording that ends before the filter has settled: the cut-off as found put back, and found so by the next */
static void
decimator_filter_put_back(void)
{
	macros(0x02, 0x0e, 0x00);
	*cell(TX_AT + TX1_PATH_SEC2) = 0x00;
	CHECK(bolero_look() && dec1_on(), "on: %s", log_text);
	dec1_off();                     /* (before dec1_settled()) */
	va_mic_off();
	CHECK((at(TX_AT + TX1_PATH_CFG0) & 0x60) == 0 && at(TX_AT + TX1_PATH_SEC2) == 0, "as found: CFG0 %#x, SEC2 %#x",
	    at(TX_AT + TX1_PATH_CFG0), at(TX_AT + TX1_PATH_SEC2));
	CHECK(bolero_look() && dec1_on(), "on again");
	CHECK(hpf_cut_off == 0, "the next finds the cut-off it was: %u", hpf_cut_off);
}

/* a read that faults takes nothing: what it would have given is the next read's, and it is not counted as one */
static void
a_read_that_faults(void)
{
	struct uio uio = { .base = (char *)got, .resid = 480 * 2, .to_kernel = false };
	bool in_order;

	ring = heard;
	hear(2000);
	fake_uiomove_fault_at = fake_uiomove_calls + 1;
	CHECK(mic_dev_read(0, &uio, 0) == EFAULT, "the fault");
	CHECK(ring_read == 0 && !ring_primed && ring_dry == 0, "nothing taken: %llu, primed %d, dry %llu",
	    (unsigned long long)ring_read, ring_primed, (unsigned long long)ring_dry);
	CHECK(read_frames(480, 0, &in_order) == 480 && in_order, "the next read from the first frame");
	fake_uiomove_fault_at = fake_uiomove_calls + 1;
	uio = (struct uio){ .base = (char *)got, .resid = 4000 * 2, .to_kernel = false };
	CHECK(mic_dev_read(0, &uio, 0) == EFAULT && ring_dry == 0 && ring_primed, "too little, and a fault: not counted dry");
	CHECK(read_frames(480, 480, &in_order) == 480 && in_order, "and the next from where the last good one ended");

	/* across the ring's end: the first part given, the second faults; the first is taken, the second not */
	put_so_far = ring_written = RING_FRAMES - 100;
	ring_read = RING_FRAMES - 100;
	hear(RING_KEEP);
	fake_uiomove_fault_at = fake_uiomove_calls + 2;
	uio = (struct uio){ .base = (char *)got, .resid = 480 * 2, .to_kernel = false };
	CHECK(mic_dev_read(0, &uio, 0) == EFAULT && ring_read == RING_FRAMES, "the part before the end taken: %llu",
	    (unsigned long long)ring_read);
	CHECK(read_frames(380, RING_FRAMES, &in_order) == 380 && in_order, "the rest the next read's");
}

/* ---- the Mi 9T's WCD937x (mic_sm7150.h) ------------------------------------------------------------------ */

#define M9_LPI          MIC937_LPI
#define M9_RESET_CFG    (M9_LPI + 24 * 0x1000)
#define M9_SLEW         0x62b6f000u

static struct { unsigned calls, busy_first; int result; char res[16]; unsigned mv; } vreg;

int
hakios_rpmh_vreg_set(const char *res, unsigned mv)
{
	vreg.calls++;
	snprintf(vreg.res, sizeof(vreg.res), "%s", res);
	vreg.mv = mv;
	if (vreg.busy_first > 0) {
		vreg.busy_first--;
		return EBUSY;
	}
	return vreg.result;
}

static void
davinci_on(void)
{
	wcd937x = true;
	swr_at = MIC937_TX_SWR;
	blocks_from_board();
}

/* how many of the writes were in [lo, hi) */
static unsigned
writes_in(uint64_t lo, uint64_t hi)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count; i++) {
		n += writes[i] >= lo && writes[i] < hi;
	}
	return n;
}

/* every write is one of the pins, the slew registers, the TX macro or the SoundWire master: the places the plan names */
static unsigned
writes_elsewhere(void)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count; i++) {
		uint64_t a = writes[i];
		bool ours = (a >= M9_LPI + 18 * 0x1000 && a < M9_LPI + 21 * 0x1000 + 8) || (a >= M9_RESET_CFG && a < M9_RESET_CFG + 8) ||
		    (a >= M9_SLEW && a < M9_SLEW + 8) || (a >= MIC937_TX_MACRO && a < MIC937_TX_MACRO + 0x1000) ||
		    (a >= MIC937_TX_SWR && a < MIC937_TX_SWR + 0x2000);

		/* (the pin pages 19 and 20 have registers 0 and 4 only: the whole page of each is looser than it needs to be, and caught by the exact checks) */
		n += !ours;
	}
	return n;
}

/* the arithmetic: drive fields, a pin's register, an ID, a variant, the board, the levels */
static void
mic937_arithmetic(void)
{
	CHECK(mic937_drive_field(2) == 0 && mic937_drive_field(8) == 3 && mic937_drive_field(16) == 7, "the fields: %u %u %u",
	    mic937_drive_field(2), mic937_drive_field(8), mic937_drive_field(16));
	CHECK(mic937_drive_field(0) == 0xff && mic937_drive_field(3) == 0xff && mic937_drive_field(18) == 0xff, "no other strength");
	CHECK(mic937_lpi_cfg(0xfffffc00, 2, 8, LPI_PULL_KEEPER, false, 0) == 0xfffffcca, "gpio18: %#x",
	    mic937_lpi_cfg(0xfffffc00, 2, 8, LPI_PULL_KEEPER, false, 0));
	CHECK(mic937_lpi_cfg(0, 3, 8, LPI_PULL_KEEPER, false, 0) == 0xce, "gpio19: %#x", mic937_lpi_cfg(0, 3, 8, LPI_PULL_KEEPER, false, 0));
	CHECK(mic937_lpi_cfg(0, 2, 16, LPI_PULL_NONE, true, 1) == 0x3c8 && mic937_lpi_cfg(0, 2, 16, LPI_PULL_NONE, true, 0) == 0x1c8,
	    "gpio24 high and low: %#x %#x", mic937_lpi_cfg(0, 2, 16, LPI_PULL_NONE, true, 1), mic937_lpi_cfg(0, 2, 16, LPI_PULL_NONE, true, 0));
	CHECK(mic937_lpi_cfg(0, 2, 8, LPI_PULL_NONE, false, 1) == 0xc8, "an input drives no level");
	CHECK(mic937_lpi_cfg(0, 6, 8, 0, false, 0) == 0xffffffffu && mic937_lpi_cfg(0, 2, 5, 0, false, 0) == 0xffffffffu &&
	    mic937_lpi_cfg(0, 2, 8, 4, false, 0) == 0xffffffffu, "a function, a strength and a pull the pins do not have");
	CHECK(mic937_lpi_offset(0) == 0 && mic937_lpi_offset(24) == 0x18000 && mic937_lpi_offset(31) == 0x1f000 &&
	    mic937_lpi_offset(32) == 0xffffffffu, "where the pins are");
	CHECK(mic937_tx_id_is_ours(0x000001170223ull) && mic937_tx_id_is_ours(0x000101170223ull) && !mic937_tx_id_is_ours(0x000001170224ull) &&
	    !mic937_tx_id_is_ours(0), "the TX device's ID, not the RX device's");
	CHECK(strcmp(mic937_variant_name(0x00), "WCD9370") == 0 && strcmp(mic937_variant_name(0x0a), "WCD9375") == 0 &&
	    strcmp(mic937_variant_name(0xea), "WCD9375") == 0 && strcmp(mic937_variant_name(0xe1), "WCD9370") == 0 && strstr(mic937_variant_name(0x04), "not known") != NULL, "variants");
	CHECK(mic937_board_is_ours("davinci", "sm7150") && !mic937_board_is_ours("davinci", "sm7350") &&
	    !mic937_board_is_ours("phone-keys", "sm7150") && !mic937_board_is_ours(NULL, "sm7150") && !mic937_board_is_ours("davinci", NULL) &&
	    !mic937_board_is_ours("davinci2", "sm7150") && !mic937_board_is_ours("davinc", "sm7150"), "only the Mi 9T");
	CHECK(mic937_level(0) == 0 && mic937_level(1) == 1 && mic937_level(2) == 2 && mic937_level(3) == 3 && mic937_level(4) == 4 &&
	    mic937_level(5) == 4 && mic937_level(1000) == 4, "levels 3 and 4 run as themselves, those past 4 as 4");
	for (unsigned i = 0; i < MIC937_PIN_COUNT; i++) {
		CHECK(mic937_swr_pins[i].gpio == 18 + i && mic937_swr_pins[i].drive_ma == 8 && mic937_swr_pins[i].pull == LPI_PULL_KEEPER,
		    "pin %u", i);
	}
}

/* where each block is, from the header and not the board file; the SoundWire pins are the three */
static void
davinci_blocks(void)
{
	davinci_on();
	CHECK(tx_macro.phys == 0x62ec0000 && va_macro.phys == 0x62f20000 && tx_swr.phys == 0x62ed0000 && lpi.phys == 0x62b40000 &&
	    lpi_slew.phys == 0x62b6f000 && tx_hctl.phys == 0, "the blocks");
	CHECK(SWR_PINS == 3 && SWR_PIN(0) == 18 && SWR_PIN(1) == 19 && SWR_PIN(2) == 20, "the pins");
}

/* another board's mic=2 gets nothing: the Mi 9T's pins are not written for a phone that is not the Mi 9T */
static void
another_board_gets_nothing(void)
{
	boot_args = "mic=2 mic_vreg=1";
	hakios_mic_dsp_up();
	CHECK(!wcd937x && level == 0 && !running, "not taken up: wcd937x %d, level %u", wcd937x, level);
	CHECK(logged("mic: disabled: this board's board.dts lists no \"mic-wcd938x\""), "said: %s", log_text);
	CHECK(write_count == 0 && vreg.calls == 0 && dsp_asked == 0, "nothing written or asked");
}

/* one vote, the macro's block 3; the two clocks; no block 4, neither asked nor given back */
static void
davinci_votes(void)
{
	davinci_on();
	dsp_will(DSP_OWN_ANSWER, 0, 21);
	CHECK(clocks_on(), "on: %s", log_text);
	CHECK(dsp_asked == 3 && dsp_heard[0].opcode == AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST && dsp_heard[0].words[0] == 3 &&
	    dsp_heard[1].opcode == AFE_SVC_CMD_SET_PARAM && dsp_heard[2].opcode == AFE_SVC_CMD_SET_PARAM, "a vote, then the clocks: %u asked",
	    dsp_asked);
	clocks_off();
	CHECK(dsp_asked == 6 && asked_since(0, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 1 && dsp_heard[5].words[0] == 3 &&
	    dsp_heard[5].words[1] == 21, "given back with its handle: %u asked", dsp_asked);
	CHECK(asked_since(0, AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST) == 1, "one vote");
}

/* the first vote refused: nothing more asked, and nothing to give back */
static void
davinci_vote_refused(void)
{
	davinci_on();
	dsp_will(DSP_RESULT, 3, 0);
	CHECK(!clocks_on() && dsp_asked == 1, "not on, one asked: %u", dsp_asked);
	clocks_off();
	CHECK(dsp_asked == 1, "nothing given back: %u", dsp_asked);
}

/* the reset pin is LPI gpio24 and no other register: low with the level written before the direction, high, then as found */
static void
davinci_reset(void)
{
	davinci_on();
	*cell(M9_RESET_CFG) = 0xfffffc05;       /* some other function and a pull, the level high */
	*cell(M9_RESET_CFG + 4) = 0;            /* an input */
	CHECK(reset_release(), "released: %s", log_text);
	CHECK(write_count == 3 && writes[0] == M9_RESET_CFG && writes[1] == M9_RESET_CFG + 4 && writes[2] == M9_RESET_CFG,
	    "config low, direction, config high: %u writes", write_count);
	CHECK(*cell(M9_RESET_CFG) == 0xfffffc00u + 0x3c8 && *cell(M9_RESET_CFG + 4) == 2, "high, an output: %#x %#x", *cell(M9_RESET_CFG),
	    *cell(M9_RESET_CFG + 4));
	CHECK(strstr(log_text, "found: config 0xfffffc05, in/out 0 (an input)") != NULL, "said what it found: %s", log_text);
	reset_restore();
	CHECK(*cell(M9_RESET_CFG) == 0xfffffc05 && *cell(M9_RESET_CFG + 4) == 0, "put back: %#x %#x", *cell(M9_RESET_CFG),
	    *cell(M9_RESET_CFG + 4));
	CHECK(writes_in(0, M9_RESET_CFG) == 0 && writes_in(M9_RESET_CFG + 8, ~0ull) == 0, "no other register written");
	reset_restore();
	CHECK(writes_in(0, ~0ull) == 6, "put back once: %u writes", write_count);
}

/* the pins found as an output driving high: said, and put back */
static void
davinci_reset_found_high(void)
{
	davinci_on();
	*cell(M9_RESET_CFG) = 0x3c8;
	*cell(M9_RESET_CFG + 4) = 2;
	CHECK(reset_release() && strstr(log_text, "(an output, high)") != NULL, "said: %s", log_text);
	reset_restore();
	CHECK(*cell(M9_RESET_CFG) == 0x3c8 && *cell(M9_RESET_CFG + 4) == 2, "as found: %#x %#x", *cell(M9_RESET_CFG), *cell(M9_RESET_CFG + 4));
}

/* the three SoundWire pins and the two slew registers, as the tree has them; nothing else; all put back */
static void
davinci_pins(void)
{
	static const uint32_t pins[] = { 18, 19, 20 }, cfg[] = { 0xca, 0xce, 0xca };

	davinci_on();
	for (unsigned i = 0; i < 3; i++) {
		*cell(M9_LPI + 0x1000 * pins[i]) = 0xabcd0000u | 0x3f5;
		*cell(M9_LPI + 0x1000 * pins[i] + 4) = 2;
	}
	*cell(M9_SLEW) = 0x11111111;
	*cell(M9_SLEW + 4) = 0x22222222;
	CHECK(pins_on(), "set up: %s", log_text);
	for (unsigned i = 0; i < 3; i++) {
		CHECK(*cell(M9_LPI + 0x1000 * pins[i]) == (0xabcd0000u | cfg[i]) && *cell(M9_LPI + 0x1000 * pins[i] + 4) == 0,
		    "gpio%u: %#x, %#x", pins[i], *cell(M9_LPI + 0x1000 * pins[i]), *cell(M9_LPI + 0x1000 * pins[i] + 4));
		CHECK(written(M9_LPI + 0x1000 * pins[i]) == 1 && written(M9_LPI + 0x1000 * pins[i] + 4) == 1, "gpio%u written once", pins[i]);
	}
	CHECK(*cell(M9_SLEW) == 0x3333 && *cell(M9_SLEW + 4) == 0xf, "the slew registers: %#x %#x", *cell(M9_SLEW), *cell(M9_SLEW + 4));
	CHECK(write_count == 8 && writes_in(0, M9_LPI + 18 * 0x1000) == 0 && writes_in(M9_LPI + 20 * 0x1000 + 8, M9_SLEW) == 0 &&
	    writes_in(M9_SLEW + 8, ~0ull) == 0, "eight writes, in the pins' and slew registers' places: %u", write_count);
	CHECK(writes_in(M9_LPI + 24 * 0x1000, M9_LPI + 24 * 0x1000 + 8) == 0, "not the reset pin");
	pins_restore();
	for (unsigned i = 0; i < 3; i++) {
		CHECK(*cell(M9_LPI + 0x1000 * pins[i]) == (0xabcd0000u | 0x3f5) && *cell(M9_LPI + 0x1000 * pins[i] + 4) == 2,
		    "gpio%u as found: %#x, %#x", pins[i], *cell(M9_LPI + 0x1000 * pins[i]), *cell(M9_LPI + 0x1000 * pins[i] + 4));
	}
	CHECK(*cell(M9_SLEW) == 0x11111111 && *cell(M9_SLEW + 4) == 0x22222222, "slew as found: %#x %#x", *cell(M9_SLEW), *cell(M9_SLEW + 4));
	pins_restore();
	CHECK(write_count == 16, "put back once: %u writes", write_count);
}

/* mic_slew=0: the slew registers neither written nor put back */
static void
davinci_pins_without_slew(void)
{
	davinci_on();
	mic_slew = 0;
	*cell(M9_SLEW) = 0x11111111;
	CHECK(pins_on(), "set up: %s", log_text);
	pins_restore();
	CHECK(writes_in(M9_SLEW, M9_SLEW + 8) == 0 && *cell(M9_SLEW) == 0x11111111, "the slew registers left alone");
	CHECK(write_count == 12, "the pins alone: %u writes", write_count);
}

/* the macro's clocks: the TX macro's registers only, the VA macro's page not touched at all, the SoundWire clock with its reset */
static void
davinci_tx_clocks(void)
{
	davinci_on();
	CHECK(tx_clocks_on(), "on: %s", log_text);
	CHECK(writes_in(MIC937_VA_MACRO, MIC937_VA_MACRO + 0x1000) == 0 && writes_in(0, MIC937_TX_MACRO) == 0 &&
	    writes_in(MIC937_TX_MACRO + 0x1000, ~0ull) == 0, "the TX macro's page alone");
	CHECK((*cell(MIC937_TX_MACRO + 0x000) & 1) && (*cell(MIC937_TX_MACRO + 0x004) & 1) && *cell(MIC937_TX_MACRO + 0x090) == 1 &&
	    *cell(MIC937_TX_MACRO + 0x008) == 1, "clock, counter, 9.6 MHz, SoundWire clock on and out of reset: %#x %#x %#x %#x",
	    *cell(MIC937_TX_MACRO + 0), *cell(MIC937_TX_MACRO + 4), *cell(MIC937_TX_MACRO + 0x90), *cell(MIC937_TX_MACRO + 8));
	CHECK(written(MIC937_TX_MACRO + 0x008) == 3, "SWR_CONTROL: reset, clock, reset over");
	tx_clocks_off();
	CHECK(writes_in(MIC937_VA_MACRO, MIC937_VA_MACRO + 0x1000) == 0, "off: the VA macro still alone");
	CHECK(!(*cell(MIC937_TX_MACRO + 0x008) & 1) && !(*cell(MIC937_TX_MACRO + 0x000) & 1) && !(*cell(MIC937_TX_MACRO + 0x004) & 1) &&
	    *cell(MIC937_TX_MACRO + 0x090) == 0, "off");
	tx_clocks_off();
	CHECK(write_count == 6 + 4, "off once: %u writes", write_count);
}

/* the master comes up and goes down with no hardware control register touched: every write is in its own block */
static void
davinci_master(void)
{
	davinci_on();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on: %s", log_text);
	CHECK(writes_in(0, MIC937_TX_SWR) == 0 && writes_in(MIC937_TX_SWR + 0x2000, ~0ull) == 0, "only the master's own registers");
	CHECK(*cell(SWR + 0x101c) == (1u << 3 | 47u << 16), "MCP_FRAME_CTRL_BANK0: %#x", *cell(SWR + 0x101c));
	CHECK(logged("the SoundWire link IS UP") && logged("next: the TX SoundWire master (0x62ed0000)"), "said: %s", log_text);
	master_off();
	CHECK(writes_in(0, MIC937_TX_SWR) == 0 && writes_in(MIC937_TX_SWR + 0x2000, ~0ull) == 0, "and down: only its own");
	CHECK(*cell(SWR + 0x0004) == 0, "off");
}

/* the TX device by the ID the tree has for it, its upper bits not judged; the RX device's is not it */
static void
davinci_codec_by_id(void)
{
	davinci_on();
	enumerated(1, 0x000001170224ull, 1);            /* its RX device's ID */
	enumerated(4, 0x000001170223ull, 1);
	CHECK(codec_wait() == 4, "device 4: %s", log_text);
	enumerated(4, 0x000001170223ull, 0);
	enumerated(6, 0x000501170223ull, 2);
	CHECK(codec_wait() == 6 && logged("(ID 0x501170223, status 2)"), "by its low 32 bits, its upper said: %s", log_text);
}

static void
davinci_codec_not_there(void)
{
	davinci_on();
	enumerated(1, 0x000001170224ull, 1);
	enumerated(4, 0x000001170223ull, 0);
	CHECK(codec_wait() == 0, "none");
	CHECK(logged("did not show up") && logged("device 1: ID 0x1170224") && logged("device 4: ID 0x1170223") && !logged("device 2:"), "said: %s", log_text);
}

/* the chip's ID and its variant, read over the bus: the efuse names it */
static void
davinci_codec_look(void)
{
	davinci_on();
	swr.modelled = swr.answers = true;
	CHECK(master_on(), "on");
	codec_device = 4;
	swr.device_reg[4][0x3401] = 0x00;
	swr.device_reg[4][0x3402] = 0x01;
	swr.device_reg[4][0x3403] = 0x0e;
	swr.device_reg[4][0x3404] = 0x00;
	swr.device_reg[4][0x34b0] = 0x0a;
	codec_look();
	CHECK(logged("DIGITAL_CHIP_ID2 (0x3403) = 0xe") && logged("DIGITAL_EFUSE_REG_0 (0x34b0) = 0xa: WCD9375"), "said: %s", log_text);
	swr.device_reg[4][0x34b0] = 0x00;
	codec_look();
	CHECK(logged("= 0: WCD9370"), "the other: %s", log_text);
	CHECK(swr.ever_set[4][0x3401] == 0 && swr.ever_set[4][0x34b0] == 0, "nothing of the codec written");
}

/* the supply: not voted unless asked for; asked for, L10A at 1.8 V; a busy mailbox waited for, a failure said and gone on */
static void
davinci_supply(void)
{
	davinci_on();
	mic_vreg = 0;
	codec_supply();
	CHECK(vreg.calls == 0 && logged("as the boot chain left them"), "not asked: %u calls", vreg.calls);
	mic_vreg = 1;
	vreg.busy_first = 2;
	codec_supply();
	CHECK(vreg.calls == 3 && strcmp(vreg.res, "ldoa10") == 0 && vreg.mv == 1800 && logged("L10A (ldoa10) voted to 1.8 V: done (error 0)"),
	    "%u calls, %s %u mV: %s", vreg.calls, vreg.res, vreg.mv, log_text);
	vreg.calls = 0;
	vreg.result = 5;
	codec_supply();
	CHECK(vreg.calls == 1 && logged("FAILED, going on (error 5)"), "a failure: %u calls: %s", vreg.calls, log_text);
	vreg.calls = 0;
	vreg.busy_first = 100;
	codec_supply();
	CHECK(vreg.calls == 10 && logged("FAILED, going on (error 16)"), "a mailbox that stays busy: %u calls", vreg.calls);
}

/* the whole of level 2: the lines that show how far it got, only the places named written, and all of it put back */
static void
davinci_level_2(void)
{
	davinci_on();
	level = 2;
	swr.modelled = swr.answers = true;
	enumerated(4, 0x000001170223ull, 1);
	swr.device_reg[4][0x34b0] = 0x0a;
	*cell(M9_RESET_CFG) = 0x1c1;
	*cell(M9_RESET_CFG + 4) = 0;
	*cell(M9_LPI + 18 * 0x1000) = 0x77;
	*cell(M9_SLEW) = 0x5;
	dsp_will(DSP_OWN_ANSWER, 0, 31);
	CHECK(path_up(), "up: %s", log_text);
	CHECK(logged("next: the codec's reset (LPI gpio24: 0x62b58000)") && logged("next: the SoundWire TX pins and bolero's slew registers") &&
	    logged("next: the TX macro's clocks and its SoundWire clock") && logged("the SoundWire link IS UP") &&
	    logged("the codec's TX device is device 4 on the bus (ID 0x1170223") && logged("the codec's DIGITAL_CHIP_ID0 (0x3401)") &&
	    logged("WCD9375") && !logged("voted to 1.8 V"), "the lines: %s", log_text);
	CHECK(vreg.calls == 0, "no supply voted by default");
	CHECK(writes_elsewhere() == 0 && writes_in(MIC937_VA_MACRO, MIC937_VA_MACRO + 0x1000) == 0, "only the named places written");
	undo();
	CHECK(*cell(M9_RESET_CFG) == 0x1c1 && *cell(M9_RESET_CFG + 4) == 0 && *cell(M9_LPI + 18 * 0x1000) == 0x77 && *cell(M9_SLEW) == 0x5,
	    "the pins and slew as found: %#x %#x %#x %#x", *cell(M9_RESET_CFG), *cell(M9_RESET_CFG + 4), *cell(M9_LPI + 18 * 0x1000), *cell(M9_SLEW));
	CHECK(!(*cell(MIC937_TX_MACRO + 8) & 1) && *cell(SWR + 4) == 0, "the clock and the master off");
	CHECK(dsp_asked == 6 && asked_since(0, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 1, "the vote given back: %u commands", dsp_asked);
	CHECK(writes_elsewhere() == 0, "and still only those places");
}

/* a codec that never shows up: the path stops there, and all that was started is undone */
static void
davinci_level_2_no_codec(void)
{
	davinci_on();
	level = 2;
	swr.modelled = swr.answers = true;
	*cell(M9_RESET_CFG) = 0x1c1;
	*cell(M9_RESET_CFG + 4) = 0;
	dsp_will(DSP_OWN_ANSWER, 0, 31);
	CHECK(!path_up(), "not up");
	undo();
	CHECK(logged("did not show up") && *cell(M9_RESET_CFG) == 0x1c1 && *cell(M9_RESET_CFG + 4) == 0, "undone: %s", log_text);
	CHECK(dsp_asked == 6, "the vote given back: %u", dsp_asked);
	CHECK(writes_elsewhere() == 0, "only the named places");
}

/* ---- the Mi 9T's levels 3 and 4: the microphone's way from the codec to the DSP ------------------------------ */

/* the numbers: the route of each input, the frame of each port, the bias fields, the ports, the tone filter and its verdict */
static void
mic937_listening_arithmetic(void)
{
	struct mic937_route r;
	struct mic937_frame f;
	uint32_t before, during, tone[8] = { 0 };

	CHECK(mic937_route_for(1, &r) && r.amic == 1 && r.adc == 1 && r.smic == 1 && r.micbias == 1 && r.codec_port == 0 && r.master_port == 2,
	    "AMIC1: ADC1, SMIC ADC0, MIC BIAS1, codec port 0, master port 2");
	CHECK(mic937_route_for(3, &r) && r.amic == 3 && r.adc == 2 && r.smic == 3 && r.micbias == 3 && r.codec_port == 1 && r.master_port == 3,
	    "AMIC3: ADC2, SMIC ADC2, MIC BIAS3, codec port 1, master port 3");
	CHECK(mic937_route_for(0, &r) && r.smic == 0 && r.adc == 1 && r.master_port == 2, "0: AMIC1's way, the decimator on ZERO");
	CHECK(!mic937_route_for(2, &r) && !mic937_route_for(4, &r) && !mic937_route_for(100, &r), "no route for the others");
	f = mic937_frame_for(2);
	CHECK(f.interval == 3 && f.offset1 == 1 && f.offset2 == 0, "master port 2: the table's [1]: %u %u %u", f.interval, f.offset1, f.offset2);
	f = mic937_frame_for(3);
	CHECK(f.interval == 3 && f.offset1 == 2 && f.offset2 == 0, "master port 3: the table's [2]");
	f = mic937_frame_for(0);
	CHECK(f.interval == 0xff, "no port 0");
	f = mic937_frame_for(6);
	CHECK(f.interval == 0xff, "no port 6");
	CHECK(mic937_micb_field(2750) == 35 && mic937_micb_field(1800) == 16 && mic937_micb_field(1000) == 0 && mic937_micb_field(2850) == 37 &&
	    mic937_micb_field(999) == 0xff && mic937_micb_field(2900) == 0xff, "the bias fields");
	CHECK(mic937_port_for(3) == 0xb037 && mic937_port_for(4) == 0xb039 && mic937_port_for(0) == 0 && mic937_port_for(5) == 0, "the ports");
	CHECK(mic937_dbfs10(0) == -999 && mic937_dbfs10(32768) == 0 && mic937_dbfs10(16384) == -60 && mic937_dbfs10(8192) == -120 &&
	    mic937_dbfs10(912) == -313 && mic937_dbfs10(127) == -480 && mic937_dbfs10(1) == -900,
	    "dBFS in tenths: %d %d %d %d %d %d %d", mic937_dbfs10(0), mic937_dbfs10(32768), mic937_dbfs10(16384), mic937_dbfs10(8192),
	    mic937_dbfs10(912), mic937_dbfs10(127), mic937_dbfs10(1));
	CHECK(strcmp(mic937_db_sign(-5), "-") == 0 && mic937_db_whole(-5) == 0 && mic937_db_tenth(-5) == 5 && mic937_db_whole(-313) == 31 &&
	    mic937_db_tenth(-313) == 3 && strcmp(mic937_db_sign(0), "") == 0 && mic937_db_whole(0) == 0, "-0.5 keeps its sign, -31.3");
	for (unsigned w = 1; w <= 60; w++) {
		CHECK(mic937_window_said(true, w), "Darwin's recording: every window of the first 30 s is said (%u)", w);
	}
	CHECK(!mic937_window_said(true, 61) && !mic937_window_said(true, 69) && mic937_window_said(true, 70) && !mic937_window_said(true, 71) &&
	    mic937_window_said(true, 100) && mic937_window_said(true, 1200), "then every 5 s");
	CHECK(mic937_window_said(false, 40) && !mic937_window_said(false, 41) && !mic937_window_said(false, 49) && mic937_window_said(false, 50),
	    "a run's own: 20 s, then every 5 s, as before");
	CHECK(MIC937_DEC_PATH_CTL(0) == 0x400 && MIC937_DEC_PATH_CFG0(1) == 0x484 && MIC937_DEC_VOL_CTL(0) == 0x40c &&
	    MIC937_DEC_PATH_SEC2(7) == 0x798 && MIC937_DEC_MUX_CFG0(0) == 0x100 && MIC937_DEC_MUX_CFG1(7) == 0x13c, "the decimators' registers");
	CHECK(mic937_isqrt(0) == 0 && mic937_isqrt(1) == 1 && mic937_isqrt(99) == 9 && mic937_isqrt(100) == 10 &&
	    mic937_isqrt(1ull << 62) == 1u << 31 && mic937_isqrt(~0ull) == 0xffffffffu, "square roots");

	/* a tone of 175.5 Hz is found at its height; 1 kHz, silence and a constant are not (the sines by their recurrence, no libm) */
	{
		struct mic937_tone t = { 0, 0, 0 }, other = { 0, 0, 0 }, quiet = { 0, 0, 0 }, constant = { 0, 0, 0 };
		double a = 0, b = 3000 * 0.0229709, k = 1.99947226925;          /* 3000 sin(2 pi 175.5 / 48000), 2 cos of it */
		double d = 0, e = 3900 * 0.130526, k1 = 1.9828897;              /* 3900 sin(2 pi 1000 / 48000) */
		uint32_t amplitude, wrong;

		for (unsigned i = 0; i < MIC937_WINDOW_FRAMES; i++) {
			double next;

			mic937_tone_add(&t, (int16_t)a);
			next = k * b - a;
			a = b;
			b = next;
			mic937_tone_add(&other, (int16_t)d);
			next = k1 * e - d;
			d = e;
			e = next;
			mic937_tone_add(&quiet, 0);
			mic937_tone_add(&constant, 1000);
		}
		amplitude = mic937_tone_amplitude(&t);
		wrong = mic937_tone_amplitude(&other);
		CHECK(amplitude > 2800 && amplitude < 3200, "175.5 Hz of 3000: %u", amplitude);
		CHECK(wrong < 60, "1 kHz of 3900 is not 175.5 Hz: %u", wrong);
		CHECK(mic937_tone_amplitude(&quiet) == 0, "silence: %u", mic937_tone_amplitude(&quiet));
		CHECK(mic937_tone_amplitude(&constant) < 20, "a constant of 1000: %u", mic937_tone_amplitude(&constant));
	}
	/* the motor's tone clipped at full scale for the whole window (a square wave: its 175.5 Hz is 4/pi of 32767): no overflow */
	{
		struct mic937_tone t = { 0, 0, 0 };
		double a = 0, b = 0.0229709, k = 1.99947226925;
		uint32_t amplitude;

		for (unsigned i = 0; i < MIC937_WINDOW_FRAMES; i++) {
			double next;

			mic937_tone_add(&t, a >= 0 ? 32767 : -32768);
			next = k * b - a;
			a = b;
			b = next;
		}
		amplitude = mic937_tone_amplitude(&t);
		CHECK(amplitude > 39000 && amplitude < 44500, "175.5 Hz clipped at full scale: %u", amplitude);
	}

	/* the verdict: the motor's windows 4 to 6 against the quiet before it (1 to 3) */
	tone[1] = tone[2] = tone[3] = 10;
	tone[4] = 2900;
	tone[5] = 3000;
	CHECK(mic937_tap_seen(tone, 8, &before, &during) && before == 10 && during == 3000, "seen: %u %u", before, during);
	CHECK(!mic937_tap_seen(tone, 6, &before, &during), "too short to say: 6 windows");
	tone[4] = tone[5] = 25;
	CHECK(!mic937_tap_seen(tone, 8, &before, &during), "too weak: 25");
	tone[1] = 400;
	tone[4] = 500;
	CHECK(!mic937_tap_seen(tone, 8, &before, &during) && before == 400 && during == 500, "not three times the quiet before it");
}

/* the way the boot-args are read: defaults, every one, and each refusal said and taken back to what runs */
static void
davinci_937_arguments(void)
{
	boot_args = "";
	mic937_args();
	CHECK(route.amic == 1 && route.adc == 1 && mic_dec == 0 && mic_port == 0xb037 && mic_gain == 6 && mic_secs == 3 && smic_input == 1 &&
	    !mic_lax, "the defaults: AMIC%u dec %u port %#x gain %u secs %u", route.amic, mic_dec, mic_port, mic_gain, mic_secs);
	CHECK(mic_vol == 20 && MIC937_VOL_DEFAULT == 20, "the digital volume's default is 20 dB (speech at 30 cm was 17 to 37 dB too low at 0): %u", mic_vol);
	boot_args = "mic_vol=7";
	mic937_args();
	CHECK(mic_vol == 7, "mic_vol=7: %u", mic_vol);
	boot_args = "mic_vol=0";
	mic937_args();
	CHECK(mic_vol == 0, "mic_vol=0 is the old behaviour (no gain): %u", mic_vol);
	boot_args = "mic_vol=41";
	mic937_args();
	CHECK(mic_vol == 40 && logged("mic_vol=41: 0 to 40 dB: taking 40"), "mic_vol=41 taken back to 40: %u: %s", mic_vol, log_text);
	boot_args = "mic_vol=20";
	mic937_args();
	boot_args = "mic_input=3 mic_dec=2 mic_port=4 mic_gain=9 mic_lax=1";
	mic937_args();
	CHECK(route.amic == 3 && route.adc == 2 && mic_dec == 2 && mic_port == 0xb039 && mic_gain == 9 && mic_lax == 1, "every one: AMIC%u dec %u "
	    "port %#x gain %u", route.amic, mic_dec, mic_port, mic_gain);
	boot_args = "mic_input=0";
	mic937_args();
	CHECK(route.smic == 0 && smic_input == 0 && route.adc == 1, "mic_input=0: the silence floor");
	boot_args = "mic_input=2 mic_dec=8 mic_port=5 mic_gain=21";
	mic937_args();
	CHECK(route.amic == 1 && mic_dec == 0 && mic_port == 0xb037 && mic_gain == 20, "refusals taken back: AMIC%u dec %u port %#x gain %u",
	    route.amic, mic_dec, mic_port, mic_gain);
	CHECK(logged("mic_input=2: there is no route for it") && logged("mic_dec=8: the decimators are 0 to 7") &&
	    logged("mic_port=5: 3 (TX_CDC_DMA_TX_3) or 4") && logged("mic_gain=21: 0 to 20: taking 20"), "said: %s", log_text);
}

/* the codec side at a level 3 or 4: the SoundWire log, in order */
struct wr {
	uint8_t device;
	uint16_t reg;
	uint8_t value;
};

/* each of `list' written, in this order, others between them allowed, starting at the log's `from'; the index of the one not found, or n */
static unsigned
in_order(const struct wr *list, unsigned n, unsigned from)
{
	unsigned at = from, found = 0;

	for (; found < n; found++) {
		while (at < swr.log_count && !(swr.log[at].device == list[found].device && swr.log[at].reg == list[found].reg &&
		    swr.log[at].value == list[found].value)) {
			at++;
		}
		if (at == swr.log_count) {
			return found;
		}
		at++;
	}
	return n;
}

#define ORDER(list, from) do { unsigned miss_ = in_order(list, sizeof(list) / sizeof(list[0]), from); \
	CHECK(miss_ == sizeof(list) / sizeof(list[0]), "the write %u of the list (%#x <- %#x) not found in order", miss_, \
	miss_ < sizeof(list) / sizeof(list[0]) ? list[miss_].reg : 0, miss_ < sizeof(list) / sizeof(list[0]) ? list[miss_].value : 0); } while (0)

/* the master and a codec with the bus up, at the Mi 9T's places; the log empty */
static void
codec937(void)
{
	/* (a scenario may begin this more than once: what the last left is cleared) */
	memset(swr.device_reg[4], 0, sizeof(swr.device_reg[4]));
	memset(swr.ever_set[4], 0, sizeof(swr.ever_set[4]));
	memset(cells, 0, sizeof(cells));
	cell_count = write_count = 0;
	swr.stuck_reg = 0;
	swr.commands = 0;
	swr.intr = swr.queued = swr.flushes = swr.jams = swr.broadcasts = 0;
	swr.jam_reg = 0;
	swr.jammed = swr.never_finishes = swr.dies_at_switch = swr.reads_unanswered = false;
	memset(swr.reads_of, 0, sizeof(swr.reads_of));
	swr_flushes = 0;
	mic_frame = 1;
	mic_div2 = 1;
	port_hctrl = 0xf0;
	(void)mic937_route_for(1, &route);
	mic_dec = 0;
	mic_gain = MIC937_GAIN_DEFAULT;
	mic_vol = MIC937_VOL_DEFAULT;
	test_bits = 0;
	mic_lax = 0;
	bias_touched = adc_touched = ports_touched = dec937_taken = dec937_settled = broken = false;
	davinci_on();
	swr.modelled = swr.answers = swr.bank_switches = true;
	CHECK(master_on(), "on");
	codec_device = 4;
	swr.log_count = 0;
}

/* wcd937x_bind() and wcd937x_init_reg(): the registers, their values, their order; and no other register written */
static void
davinci_937_codec_init(void)
{
	static const struct wr wanted[] = {
		{ 4, 0x3474, 0 }, { 4, 0x3475, 0 }, { 4, 0x3476, 0 },
		{ 4, 0x3022, 35 }, { 4, 0x3023, 16 }, { 4, 0x3025, 35 },                /* MICB1, 2, 3: 2750, 1800, 2750 mV */
		{ 4, 0x3103, 0x0e }, { 4, 0x3103, 0x8e }, { 4, 0x3103, 0xce },          /* SLEEP_CTL */
		{ 4, 0x312a, 0xef }, { 4, 0x3029, 0x80 },
		{ 4, 0x3001, 0x80 }, { 4, 0x3001, 0xc0 }, { 4, 0x3001, 0x80 },          /* ANA_BIAS: 0x80, 0x40 set, 0x40 taken away */
		{ 4, 0x30ce, 0x3a }, { 4, 0x30b6, 0x02 }, { 4, 0x30e2, 0xd9 },
		{ 4, 0x306b, 0xfa }, { 4, 0x306e, 0xfa }, { 4, 0x3071, 0xfa },
	};

	codec937();
	swr.device_reg[4][0x3474] = swr.device_reg[4][0x3475] = swr.device_reg[4][0x3476] = 0xff;
	swr.device_reg[4][0x312a] = 0xff;
	CHECK(codec_init_937x(), "set up: %s", log_text);
	ORDER(wanted, 0);
	for (unsigned i = 0; i < swr.log_count; i++) {
		bool known = false;

		for (size_t j = 0; j < sizeof(wanted) / sizeof(wanted[0]); j++) {
			known = known || (swr.log[i].reg == wanted[j].reg && swr.log[i].device == 4);
		}
		CHECK(known, "a register nobody asked for: %#x (device %u)", swr.log[i].reg, swr.log[i].device);
	}
	CHECK(logged("the codec is set up as wcd937x_bind() and wcd937x_init_reg() set it up (mic biases 1 and 3 at 2750 mV, 2 at 1800 mV)"),
	    "said: %s", log_text);
	CHECK(swr.log_count == 20, "20 writes: %u", swr.log_count);
	/* a register that does not take it stops it: nothing after it */
	codec937();
	swr.stuck_reg = 0x3103;
	CHECK(!codec_init_937x(), "stopped");
	CHECK(swr.device_reg[4][0x312a] == 0 && swr.device_reg[4][0x3001] == 0, "nothing after SLEEP_CTL written");
	CHECK(logged("STOPPING HERE"), "said");
}

/* mic_lax=1: a register that does not read back is said and gone past, not a stop */
static void
davinci_937_lax(void)
{
	codec937();
	swr.stuck_reg = 0x3103;
	mic_lax = 1;
	CHECK(codec_init_937x(), "gone on: %s", log_text);
	CHECK(logged("0x3103 <- 0x0e, but it reads 0x00: going on (mic_lax=1)") && swr.device_reg[4][0x3001] == 0x80, "said: %s", log_text);
	mic_lax = 0;
}

/* MIC BIAS1 on and its ADC: registers, values, order; AMIC3 is ADC2 with the mux on INP3 and MIC BIAS3 */
static void
davinci_937_bias_and_adc(void)
{
	static const struct wr wanted[] = {
		{ 4, 0x3409, 0xe0 }, { 4, 0x3408, 0x10 }, { 4, 0x306c, 0x01 }, { 4, 0x306f, 0x01 }, { 4, 0x3072, 0x01 }, { 4, 0x3022, 0x63 },
		{ 4, 0x300e, 0x06 }, { 4, 0x3408, 0x18 }, { 4, 0x3457, 0x02 }, { 4, 0x300f, 0x40 }, { 4, 0x3010, 0x40 }, { 4, 0x3011, 0x40 },
		{ 4, 0x3409, 0xf0 }, { 4, 0x300e, 0x86 }, { 4, 0x300f, 0x00 }, { 4, 0x300f, 0x80 }, { 4, 0x3010, 0xc0 }, { 4, 0x3011, 0xc0 },
	};
	static const struct wr third[] = {
		{ 4, 0x3025, 0x63 }, { 4, 0x300f, 0x06 }, { 4, 0x3127, 0x80 }, { 4, 0x300f, 0x46 }, { 4, 0x300e, 0x80 }, { 4, 0x300f, 0x06 },
		{ 4, 0x300f, 0x86 },
	};

	codec937();
	swr.device_reg[4][0x3022] = 35;
	CHECK(micbias_937x_on() && adc_937x_on(), "on: %s", log_text);
	ORDER(wanted, 0);
	CHECK(swr.device_reg[4][0x3022] == 0x63 && swr.device_reg[4][0x3025] == 0 && swr.device_reg[4][0x3127] == 0, "MIC BIAS1 alone, not ADC2's mux");
	CHECK(logged("MIC BIAS1 on (2750 mV)") && logged("ADC1 on, gain 6, its request on"), "said: %s", log_text);
	for (unsigned i = 0; i < swr.log_count; i++) {
		CHECK(swr.log[i].device == 4 && swr.log[i].reg != 0x3127 && swr.log[i].reg != 0x3023 && swr.log[i].reg != 0x3025, "only ADC1's: %#x", swr.log[i].reg);
	}

	codec937();
	CHECK(mic937_route_for(3, &route), "route");
	swr.device_reg[4][0x3025] = 35;
	CHECK(micbias_937x_on() && adc_937x_on(), "AMIC3: %s", log_text);
	ORDER(third, 0);
	CHECK(logged("MIC BIAS3 on (2750 mV)") && logged("ADC2 on, gain 6, its request on") && swr.device_reg[4][0x3022] == 0, "said: %s", log_text);
	CHECK(swr.ever_set[4][0x300e] == 0x80, "ADC1's gain not written: %#x", swr.ever_set[4][0x300e]);

	/* mic_test=1: no bias; a gain of mic_gain */
	codec937();
	test_bits = 1;
	mic_gain = 20;
	CHECK(micbias_937x_on() && adc_937x_on(), "no bias");
	CHECK((swr.device_reg[4][0x3022] & 0xc0) == 0 && swr.device_reg[4][0x300e] == 0x94, "bias off, gain 20: %#x %#x",
	    swr.device_reg[4][0x3022], swr.device_reg[4][0x300e]);

	/* it all taken down: the ADC and the bias off, the clocks back */
	codec937();
	CHECK(micbias_937x_on() && adc_937x_on(), "on");
	codec_937x_off();
	CHECK(swr.device_reg[4][0x3022] == 0x00 && !(swr.device_reg[4][0x300e] & 0x80) && !(swr.device_reg[4][0x300f] & 0x80) &&
	    !(swr.device_reg[4][0x3010] & 0x80) && !(swr.device_reg[4][0x3011] & 0x80) && swr.device_reg[4][0x3409] == 0 &&
	    swr.device_reg[4][0x3408] == 0, "off: bias %#x, clocks %#x %#x", swr.device_reg[4][0x3022], swr.device_reg[4][0x3409],
	    swr.device_reg[4][0x3408]);
	CHECK(logged("MIC BIAS1 and the ADC off") && !bias_touched && !adc_touched, "said: %s", log_text);
}

/* a link that stops answering: the bias off is tried once, not for ever, and said */
static void
davinci_937_off_without_link(void)
{
	codec937();
	CHECK(micbias_937x_on(), "on");
	swr.answers = false;
	codec_937x_off();
	CHECK(logged("MIC BIAS1 and the ADC off (NOT ALL: the link did not answer)") && !bias_touched, "said: %s", log_text);
}

/* the SoundWire port: the order Android's master writes it in, both banks, only the port it is for; then off again */
static void
davinci_937_datapath(void)
{
	static const struct wr on[] = {
		{ 0xf, 0x00f0, 1 },                                                     /* the devices' clock halved, in the bank not in use */
		{ 4, 0x130, 1 }, { 4, 0x132, 3 }, { 4, 0x134, 1 }, { 4, 0x135, 0 }, { 4, 0x138, 0 },
		{ 0xf, 0x0070, 0x0f },                                                  /* the bank switch */
		{ 4, 0x120, 1 }, { 4, 0x122, 3 }, { 4, 0x124, 1 }, { 4, 0x125, 0 }, { 4, 0x128, 0 },
	};
	static const struct wr off[] = {
		{ 4, 0x120, 0 }, { 0xf, 0x0060, 0x08 }, { 4, 0x130, 0 },
	};

	codec937();
	CHECK(datapath_937x_on(), "on: %s", log_text);
	ORDER(on, 0);
	CHECK(*cell(SWR + 0x1224) == 0x01000103 && *cell(SWR + 0x1264) == 0x01000103, "master port 2's DP_PORT_CTRL, both banks: %#x %#x",
	    *cell(SWR + 0x1224), *cell(SWR + 0x1264));
	CHECK(*cell(SWR + 0x1228) == 0 && *cell(SWR + 0x1268) == 0 && *cell(SWR + 0x1234) == 0xf0 && *cell(SWR + 0x1274) == 0xf0,
	    "its second control and hstop: %#x %#x %#x %#x", *cell(SWR + 0x1228), *cell(SWR + 0x1268), *cell(SWR + 0x1234), *cell(SWR + 0x1274));
	CHECK(*cell(SWR + 0x105c) == (1u << 3 | 7u | 5u << 16), "the frame, 50 x 16, in the bank to come: %#x", *cell(SWR + 0x105c));
	CHECK(*cell(SWR + 0x104c) == 1 && logged("the master is in bank 1 now (asked for 1)"), "switched: %s", log_text);
	CHECK(writes_in(SWR + 0x1100, SWR + 0x1200) == 0 && writes_in(SWR + 0x1300, SWR + 0x2000) == 0, "no other port of the master written");
	CHECK(swr.ever_set[4][0x220] == 0 && swr.ever_set[4][0x230] == 0 && swr.ever_set[4][0x121] == 0, "no other port of the codec");
	CHECK(written(SWR + 0x1224) == 1 && written(SWR + 0x1264) == 1, "each bank's control once");
	/* off */
	{
		unsigned from = swr.log_count;

		datapath_937x_off();
		ORDER(off, from);
		CHECK(swr.device_reg[4][0x120] == 0 && swr.device_reg[4][0x130] == 0 && *cell(SWR + 0x1224) == 0x103 && *cell(SWR + 0x1264) == 0x103 &&
		    *cell(SWR + 0x104c) == 0, "off: channel off in both banks, the master's too, back in bank 0: %#x", *cell(SWR + 0x1224));
		CHECK(*cell(SWR + 0x101c) == (1u << 3 | 47u << 16), "the frame back to 50 x 2: %#x", *cell(SWR + 0x101c));
		datapath_937x_off();
		CHECK(swr.log_count == from + 4 || swr.log_count == from + 3, "off once: %u writes", swr.log_count - from);
	}
	/* AMIC3's: the codec's port 1 on the master's port 3 */
	codec937();
	CHECK(mic937_route_for(3, &route), "route");
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(swr.device_reg[4][0x230] == 1 && swr.device_reg[4][0x232] == 3 && swr.device_reg[4][0x234] == 2 && swr.device_reg[4][0x220] == 1 &&
	    swr.device_reg[4][0x120] == 0, "the codec's port 2: %#x %#x %#x", swr.device_reg[4][0x230], swr.device_reg[4][0x232], swr.device_reg[4][0x234]);
	CHECK(*cell(SWR + 0x1324) == 0x01000203 && *cell(SWR + 0x1364) == 0x01000203 && writes_in(SWR + 0x1200, SWR + 0x1300) == 0,
	    "the master's port 3: %#x", *cell(SWR + 0x1324));
}

/* a bank that does not switch is said and stopped; the port is then undone all the same */
static void
davinci_937_bank_does_not_switch(void)
{
	codec937();
	swr.bank_switches = false;
	CHECK(!datapath_937x_on(), "stopped");
	CHECK(logged("the master is in bank 0 now (asked for 1)"), "said: %s", log_text);
	datapath_937x_off();
	CHECK(swr.device_reg[4][0x130] == 0 && !ports_touched, "undone");
}

/* the phone's failure (logs/004355-run.log): a read with no answer jams the master's FIFO; flushed (as Android's handler does), the codec answers again */
static void
davinci_937_fifo_jam_is_flushed(void)
{
	uint8_t v = 0;

	codec937();
	swr.device_reg[4][0x300f] = 0x80;
	swr.jam_reg = 0x60;
	test_bits = 4;                          /* (the read of SCP_FRAME_CTRL_BANK0 that did it) */
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(swr.jams >= 1 && swr.flushes >= 1 && !swr.jammed && swr.queued == 0, "jammed %u, flushed %u, jammed now %d, queued %u", swr.jams,
	    swr.flushes, swr.jammed, swr.queued);
	CHECK(logged("register 0x60: no answer") && logged("the command FIFO flushed (after a read with no answer)"), "said: %s", log_text);
	CHECK(swr_read(4, 0x300f, &v) && v == 0x80, "a register of the codec reads after it: %#x", v);
	swr.jam_reg = 0;
	CHECK(codec_bits(0x300f, 0x40, 0x00) && !broken, "and the hold's read-modify-write goes through");
	CHECK(swr.device_reg[4][0x120] == 1 && swr.device_reg[4][0x130] == 1, "both banks written");
	/* the same with no flush: the model's FIFO stays stuck, and the reads after the first do not come back */
	codec937();
	swr.jam_reg = 0x300f;
	swr.device_reg[4][0x300f] = 0x80;
	CHECK(!swr_read(4, 0x300f, &v) && swr.flushes == 2 && !swr.jammed, "a read that jams, flushed twice and not stuck after: %u", swr.flushes);
}

/* by default the frame registers (0x60, 0x70) are not read at all, and the codec's DEVICE_ID_0 is, after each step of the switch */
static void
davinci_937_frame_registers_not_read(void)
{
	codec937();
	swr.jam_reg = 0x60;
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(swr.reads_of[0x60] == 0 && swr.reads_of[0x70] == 0 && swr.jams == 0 && swr.flushes == 0, "not read: %u %u, jams %u", swr.reads_of[0x60],
	    swr.reads_of[0x70], swr.jams);
	CHECK(swr.reads_of[0x50] == 2 && swr.reads_of[0x120] == 1 && swr.reads_of[0x130] == 1 && swr.reads_of[0x134] == 1, "the ports' registers and DEVICE_ID_0 read: %u",
	    swr.reads_of[0x50]);
	CHECK(logged("right after the bank switch: the codec answers") && logged("with the port in both banks: the codec answers"), "said: %s", log_text);
	CHECK(logged("SoundWire (before the port): interrupts") && logged("SoundWire (right after the bank switch): interrupts") &&
	    logged("SoundWire (the port in the bank to come, before the switch)"), "the state said at each point: %s", log_text);
	CHECK(logged("finished after") && swr.broadcasts == 1, "the broadcast's interrupt seen: %s", log_text);
}

/* a codec that does not answer after the switch: said, the state with it, and a stop (mic_lax=1: gone on from) */
static void
davinci_937_codec_dead_after_the_switch(void)
{
	codec937();
	swr.dies_at_switch = true;
	CHECK(!datapath_937x_on(), "stopped");
	CHECK(logged("right after the bank switch: THE CODEC DOES NOT ANSWER") && logged("STOPPING HERE") && logged("SoundWire (right after the bank switch)"),
	    "said: %s", log_text);
	CHECK(swr.reads_of[0x50] == 4 && swr.flushes == 4 && swr.queued == 0, "DEVICE_ID_0 asked twice (each given again at the third look): %u %u", swr.reads_of[0x50],
	    swr.flushes);
	datapath_937x_off();
	codec937();
	swr.dies_at_switch = true;
	mic_lax = 1;
	CHECK(datapath_937x_on(), "mic_lax=1 goes on: %s", log_text);
	CHECK(logged("going on (mic_lax=1)"), "said: %s", log_text);
}

/* a broadcast whose interrupt does not come is said (and waited for no longer than 100 ms) */
static void
davinci_937_broadcast_not_finished(void)
{
	codec937();
	swr.never_finishes = true;
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(logged("NOT FINISHED after 100 ms"), "said: %s", log_text);
}

/* mic_div2=0: everything as Android has it but the half-rate command */
static void
davinci_937_no_div2(void)
{
	codec937();
	mic_div2 = 0;
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(swr.ever_set[0xf][0xe0] == 0 && swr.ever_set[0xf][0xf0] == 0 && swr.ever_set[0xf][0x70] == 0x0f && swr.broadcasts == 1 &&
	    swr.device_reg[4][0x120] == 1 && swr.device_reg[4][0x130] == 1 && *cell(SWR + 0x104c) == 1, "no DIV2, the frame and the switch all the same");
}

/* mic_frame=0: no frame, no bank switch, no half-rate command; the port in both banks, hstop 1; off in both banks */
static void
davinci_937_frame_0(void)
{
	unsigned frames;

	codec937();
	mic_frame = 0;
	frames = written(SWR + 0x101c);         /* (the master's start wrote bank 0's frame once) */
	CHECK(datapath_937x_on(), "on: %s", log_text);
	CHECK(swr.broadcasts == 0 && *cell(SWR + 0x104c) == 0 && written(SWR + 0x101c) == frames && written(SWR + 0x105c) == 0, "no switch, no frame: %u %#x",
	    swr.broadcasts, *cell(SWR + 0x104c));
	CHECK(swr.ever_set[0xf][0xe0] == 0 && swr.ever_set[0xf][0xf0] == 0 && swr.ever_set[0xf][0x60] == 0 && swr.ever_set[0xf][0x70] == 0, "to all: nothing");
	CHECK(swr.device_reg[4][0x120] == 1 && swr.device_reg[4][0x130] == 1 && swr.device_reg[4][0x122] == 3 && swr.device_reg[4][0x132] == 3 &&
	    swr.device_reg[4][0x124] == 1 && swr.device_reg[4][0x134] == 1, "the codec's port in both banks");
	CHECK(*cell(SWR + 0x1224) == 0x01000103 && *cell(SWR + 0x1264) == 0x01000103 && *cell(SWR + 0x1234) == 0x10 && *cell(SWR + 0x1274) == 0x10,
	    "the master's port 2 in both banks, hstop 1: %#x %#x", *cell(SWR + 0x1234), *cell(SWR + 0x1274));
	CHECK(logged("mic_frame=0: the frame stays 50 x 2, no bank switch: the port in bank 0 (in use) and bank 1"), "said: %s", log_text);
	datapath_937x_off();
	CHECK(swr.device_reg[4][0x120] == 0 && swr.device_reg[4][0x130] == 0 && *cell(SWR + 0x1224) == 0x103 && *cell(SWR + 0x1264) == 0x103 &&
	    swr.broadcasts == 0 && written(SWR + 0x101c) == frames, "off: both banks, still no frame, no switch");
	CHECK(port_hctrl == 0xf0, "the next run's hstop is Android's again");
}

/* only these of the TX macro's registers: its clocks, and decimator mic_dec's */
static unsigned
tx_macro_strays(unsigned dec)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count; i++) {
		uint64_t a = writes[i];
		uint64_t off = a - MIC937_TX_MACRO;

		if (a >= MIC937_TX_MACRO && a < MIC937_TX_MACRO + 0x1000) {
			n += !(off == 0x000 || off == 0x004 || off == 0x008 || off == 0x090 || off == 0x100 + 8 * dec || off == 0x104 + 8 * dec ||
			    off == 0x400 + 0x80 * dec || off == 0x404 + 0x80 * dec || off == 0x40c + 0x80 * dec || off == 0x418 + 0x80 * dec);
		}
	}
	return n;
}

/* decimator 0: its muxes, the 48 kHz, the mute, the filter pulsed; at 50 ms the hold let go; at 150 ms unmuted; off, all put back */
static void
davinci_937_decimator(void)
{
	codec937();
	swr.device_reg[4][0x300f] = 0x40;
	CHECK(dec937_on(), "on: %s", log_text);
	CHECK((*cell(MIC937_TX_MACRO + 0x100) & 0x0f) == 1 && (*cell(MIC937_TX_MACRO + 0x104) & 3) == 1 && *cell(MIC937_TX_MACRO + 0x400) == 0x34 &&
	    *cell(MIC937_TX_MACRO + 0x404) == 0x40 && *cell(MIC937_TX_MACRO + 0x418) == 0,
	    "SMIC ADC0, SWR_MIC, 48 kHz muted and on, 150 Hz, the gate pulsed: %#x %#x %#x %#x %#x", *cell(MIC937_TX_MACRO + 0x100),
	    *cell(MIC937_TX_MACRO + 0x104), *cell(MIC937_TX_MACRO + 0x400), *cell(MIC937_TX_MACRO + 0x404), *cell(MIC937_TX_MACRO + 0x418));
	CHECK(written(MIC937_TX_MACRO + 0x418) == 3, "SEC2: the gate open, then pulsed on and off: %u", written(MIC937_TX_MACRO + 0x418));
	CHECK(*cell(MIC937_TX_MACRO + 0x40c) == 20 && written(MIC937_TX_MACRO + 0x40c) == 1 &&
	    logged("mic: TX_VOL_CTL (decimator 0): 20 dB asked (found 0), reads 0x14\n"), "TX_VOL_CTL is mic_vol dB, once: %u: %s",
	    *cell(MIC937_TX_MACRO + 0x40c), log_text);
	CHECK(logged("decimator 0 on, SMIC MUX ADC0, high-pass found at 4 Hz") && tx_macro_strays(0) == 0 && writes_in(0, MIC937_TX_MACRO) == 0 &&
	    writes_in(MIC937_VA_MACRO, MIC937_VA_MACRO + 0x1000) == 0, "said, and only decimator 0 and the clocks: %s", log_text);
	CHECK(swr.log_count == 0, "no codec register yet");
	CHECK(dec937_settled_now(), "settled");
	CHECK(!(swr.device_reg[4][0x300f] & 0x40) && *cell(MIC937_TX_MACRO + 0x404) == 0x00 && *cell(MIC937_TX_MACRO + 0x418) == 0x01,
	    "the ADC's hold let go, the high-pass as found, the gate pulsed: %#x %#x %#x", swr.device_reg[4][0x300f], *cell(MIC937_TX_MACRO + 0x404),
	    *cell(MIC937_TX_MACRO + 0x418));
	CHECK(*cell(MIC937_TX_MACRO + 0x400) == 0x34 && dec937_unmute() && *cell(MIC937_TX_MACRO + 0x400) == 0x24, "unmuted: %#x",
	    *cell(MIC937_TX_MACRO + 0x400));
	dec937_off();
	CHECK(*cell(MIC937_TX_MACRO + 0x100) == 0 && *cell(MIC937_TX_MACRO + 0x104) == 0 && *cell(MIC937_TX_MACRO + 0x400) == 0 &&
	    *cell(MIC937_TX_MACRO + 0x404) == 0 && *cell(MIC937_TX_MACRO + 0x418) == 0 && !dec937_taken &&
	    *cell(MIC937_TX_MACRO + 0x40c) == 0 && !vol937_taken, "all put back as found (the volume too): %u", *cell(MIC937_TX_MACRO + 0x40c));
	CHECK(tx_macro_strays(0) == 0, "and still only those");
	dec937_off();
}

/* the same for AMIC3 on decimator 2: ADC2's hold (bit 5), mux 3, the other decimator's registers */
static void
davinci_937_decimator_adc2(void)
{
	codec937();
	CHECK(mic937_route_for(3, &route), "route");
	mic_dec = 2;
	swr.device_reg[4][0x300f] = 0x60;
	CHECK(dec937_on(), "on: %s", log_text);
	CHECK((*cell(MIC937_TX_MACRO + 0x110) & 0x0f) == 3 && (*cell(MIC937_TX_MACRO + 0x114) & 3) == 1 && *cell(MIC937_TX_MACRO + 0x500) == 0x34 &&
	    *cell(MIC937_TX_MACRO + 0x400) == 0, "decimator 2: %#x %#x %#x", *cell(MIC937_TX_MACRO + 0x110), *cell(MIC937_TX_MACRO + 0x114),
	    *cell(MIC937_TX_MACRO + 0x500));
	CHECK(dec937_settled_now() && swr.device_reg[4][0x300f] == 0x40, "ADC2's hold is bit 5: %#x", swr.device_reg[4][0x300f]);
	CHECK(tx_macro_strays(2) == 0 && *cell(MIC937_TX_MACRO + 0x48c) == 0 && *cell(MIC937_TX_MACRO + 0x50c) == 20, "only decimator 2, and its volume alone: %u",
	    *cell(MIC937_TX_MACRO + 0x50c));
	dec937_off();
	CHECK(*cell(MIC937_TX_MACRO + 0x500) == 0 && *cell(MIC937_TX_MACRO + 0x110) == 0 && *cell(MIC937_TX_MACRO + 0x50c) == 0, "put back");
}

/* the high-pass found at 150 Hz already: not touched; mic_test=2 holds the ADC's input and leaves it held */
static void
davinci_937_decimator_found_at_150(void)
{
	codec937();
	*cell(MIC937_TX_MACRO + 0x404) = 0x40;
	CHECK(dec937_on() && logged("high-pass found at 150 Hz") && written(MIC937_TX_MACRO + 0x418) == 1, "no pulse: %u", written(MIC937_TX_MACRO + 0x418));
	CHECK(dec937_settled_now() && written(MIC937_TX_MACRO + 0x418) == 1 && *cell(MIC937_TX_MACRO + 0x404) == 0x40, "and none after");
	dec937_off();
	CHECK(*cell(MIC937_TX_MACRO + 0x404) == 0x40, "found value put back");
	/* the volume as found (5) and a mic_vol of 0: written as 0, and 5 put back */
	codec937();
	*cell(MIC937_TX_MACRO + 0x40c) = 5;
	mic_vol = 0;
	CHECK(dec937_on() && *cell(MIC937_TX_MACRO + 0x40c) == 0 && logged("TX_VOL_CTL (decimator 0): 0 dB asked (found 0x5), reads 0\n"),
	    "mic_vol=0: %u: %s", *cell(MIC937_TX_MACRO + 0x40c), log_text);
	dec937_off();
	CHECK(*cell(MIC937_TX_MACRO + 0x40c) == 5, "the volume found is put back: %u", *cell(MIC937_TX_MACRO + 0x40c));
	mic_vol = MIC937_VOL_DEFAULT;
	codec937();
	test_bits = 2;
	swr.device_reg[4][0x300f] = 0x40;
	CHECK(dec937_on() && dec937_settled_now() && swr.device_reg[4][0x300f] == 0x40, "mic_test=2: the hold stays");
}

/* the DSP's port: the channel mask is the decimator's bit, and the port is mic_port's */
static void
davinci_937_dsp_port(void)
{
	bool found = false;

	davinci_on();
	mic_dec = 2;
	mic_port = 0xb039;
	CHECK(dsp_port_on(), "on: %s", log_text);
	CHECK(logged("the port TX_CDC_DMA_TX_4 (0xb039): 1 channel of 16 bits at 48 kHz, decimator 2"), "said: %s", log_text);
	for (unsigned i = 0; i < 64; i++) {
		if (dsp_heard[i].opcode == AFE_PORT_CMD_SET_PARAM_V2) {
			for (unsigned w = 0; w + 3 < 16; w++) {
				if (dsp_heard[i].words[w] == 1 && dsp_heard[i].words[w + 1] == 48000 && dsp_heard[i].words[w + 2] == 16 &&
				    dsp_heard[i].words[w + 3] == (4u << 16 | 1u)) {
					found = true;
				}
			}
			CHECK((dsp_heard[i].words[0] & 0xffff) == 0xb039, "for the port %#x", dsp_heard[i].words[0]);
		}
	}
	CHECK(found, "version 1, 48 kHz, 16 bits, 1 channel, mask 1 << 2");
}

/* the way up with the DSP answering and a codec on the bus: the stages in their order, all in the places named, then all put back */
static void
set_up_for_level(unsigned wanted)
{
	davinci_on();
	level = wanted;
	swr.modelled = swr.answers = swr.bank_switches = true;
	enumerated(4, 0x000001170223ull, 1);
	swr.device_reg[4][0x34b0] = 0x0a;
	*cell(M9_RESET_CFG) = 0x1c1;
	*cell(M9_RESET_CFG + 4) = 0;
	*cell(M9_LPI + 18 * 0x1000) = 0x77;
	*cell(M9_SLEW) = 0x5;
	dsp_smart = true;
	dsp_memory_there = true;
	dsp_feed = false;
}

static bool
before(const char *a, const char *b)
{
	const char *x = strstr(log_text, a), *y = strstr(log_text, b);

	return x != NULL && y != NULL && x < y;
}

static void
davinci_level_3_up_and_down(void)
{
	set_up_for_level(3);
	CHECK(path_up(), "up: %s", log_text);
	CHECK(before("the codec's TX device is device 4", "the codec is set up as wcd937x_bind()") &&
	    before("the codec is set up as wcd937x_bind()", "the device path from port 0xb037 is open") &&
	    before("the device path from port 0xb037 is open", "the port TX_CDC_DMA_TX_3 (0xb037)") &&
	    before("the port TX_CDC_DMA_TX_3 (0xb037)", "MIC BIAS1 on (2750 mV)") && before("MIC BIAS1 on (2750 mV)", "decimator 0 on") &&
	    before("decimator 0 on", "ADC1 on, gain 6") && before("ADC1 on, gain 6", "the banks switched"), "the stages in order: %s", log_text);
	CHECK(logged("the microphone: AMIC1, ADC1 (SMIC MUX ADC0), MIC BIAS1, the codec's data port 1 on the master's port 2, decimator 0, AFE port 0xb037"),
	    "said: %s", log_text);
	CHECK(writes_elsewhere() == 0 && writes_in(MIC937_VA_MACRO, MIC937_VA_MACRO + 0x1000) == 0 && tx_macro_strays(0) == 0, "only the named places");
	CHECK(writes_in(SWR + 0x1100, SWR + 0x1200) == 0 && writes_in(SWR + 0x1300, SWR + 0x2000) == 0, "only the master's port 2");
	CHECK(vreg.calls == 0, "no supply voted by default");
	CHECK(asked(ADM_CMD_DEVICE_OPEN_V5) == 1 && asked(AFE_PORT_CMD_DEVICE_START) == 1 && asked(AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 0,
	    "the DSP: one path, one start");
	CHECK((swr.device_reg[4][0x3022] & 0xc0) == 0x40 && (swr.device_reg[4][0x300e] & 0x80) && swr.device_reg[4][0x120] == 1 &&
	    swr.device_reg[4][0x130] == 1 && *cell(SWR + 0x1224) == 0x01000103 && (*cell(MIC937_TX_MACRO + 0x400) & 0x20), "all on");
	CHECK(dec937_settled_now() && dec937_unmute() && *cell(MIC937_TX_MACRO + 0x400) == 0x24, "settled and unmuted");
	/* L10A (the Bluetooth's too) is never asked for here */
	undo();
	CHECK(*cell(M9_RESET_CFG) == 0x1c1 && *cell(M9_RESET_CFG + 4) == 0 && *cell(M9_LPI + 18 * 0x1000) == 0x77 && *cell(M9_SLEW) == 0x5,
	    "the pins and slew as found");
	CHECK(!(swr.device_reg[4][0x3022] & 0xc0) && !(swr.device_reg[4][0x300e] & 0x80) && swr.device_reg[4][0x120] == 0 &&
	    swr.device_reg[4][0x130] == 0 && *cell(MIC937_TX_MACRO + 0x400) == 0 && !(*cell(MIC937_TX_MACRO + 8) & 1) && *cell(SWR + 4) == 0,
	    "the micbias off, the ADC off, the port off, the decimator off, the clocks and the master off");
	CHECK(asked(AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 1 && asked(AFE_PORT_CMD_DEVICE_STOP) == 1 &&
	    asked(ADM_CMD_DEVICE_CLOSE_V5) == 1, "the DSP: the port stopped, the path closed, the vote given back");
	CHECK(writes_elsewhere() == 0, "and still only those places");
	CHECK(vreg.calls == 0, "no supply touched");
}

/* a run that stops half way (the bank not switching): everything begun is undone, the bias too */
static void
davinci_level_3_stops_half_way(void)
{
	set_up_for_level(3);
	swr.bank_switches = false;
	CHECK(!path_up(), "not up");
	undo();
	CHECK(!(swr.device_reg[4][0x3022] & 0xc0) && !(swr.device_reg[4][0x300e] & 0x80) && swr.device_reg[4][0x130] == 0 &&
	    *cell(MIC937_TX_MACRO + 0x400) == 0 && *cell(SWR + 4) == 0 && *cell(M9_RESET_CFG) == 0x1c1, "undone: %s", log_text);
	CHECK(asked(AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) == 1, "the vote given back");
	CHECK(writes_elsewhere() == 0, "only the named places");
}

/* mic_vreg=1 at level 3: L10A voted, never switched off (nothing else of the regulators asked) */
static void
davinci_level_3_supply(void)
{
	set_up_for_level(3);
	mic_vreg = 1;
	CHECK(path_up(), "up: %s", log_text);
	undo();
	CHECK(vreg.calls == 1 && strcmp(vreg.res, "ldoa10") == 0 && vreg.mv == 1800, "L10A raised once and left: %u calls, %s %u", vreg.calls, vreg.res, vreg.mv);
}

/* mic_adc=0: the port and the decimator without the bias and the ADC */
static void
davinci_level_3_without_adc(void)
{
	set_up_for_level(3);
	adc_on = 0;
	CHECK(path_up(), "up: %s", log_text);
	CHECK(swr.device_reg[4][0x3022] == 0x23 && swr.ever_set[4][0x300e] == 0 && swr.device_reg[4][0x120] == 1, "the port, not the bias and ADC");
	undo();
}

/* the motor: samples with 175.5 Hz in them from 2 s to 3 s; the DSP hands each read back, a few ms after */
static bool feed_motor = true;
static volatile bool feed_run;
static uint64_t feed_pos;

static int16_t
feed_value(void)
{
	static double a = 0, b = 3000 * 0.0229709;
	static uint32_t noise = 12345;
	double v = 0;
	double next = 1.99947226925 * b - a;

	a = b;
	b = next;
	noise = noise * 1664525u + 1013904223u;
	v = (double)((int)(noise >> 27) - 16);
	if (feed_motor && feed_pos >= 96000 && feed_pos < 144000) {
		v += a;
	}
	feed_pos++;
	return (int16_t)v;
}

static void *
the_dsp_feeds(void *unused)
{
	uint32_t done[6] = { 0, 0, 0, 0, MIC_PERIOD_BYTES, 0 };

	while (feed_run) {
		uint32_t token;
		int16_t *at;

		if (feed_out == __atomic_load_n(&feed_in, __ATOMIC_ACQUIRE)) {
			usleep(500);
			continue;
		}
		token = feed_queue[feed_out % 256];
		at = (int16_t *)(mic_memory + 4096 * (token & 0x3fffffff));
		for (unsigned i = 0; i < MIC_PERIOD_FRAMES; i++) {
			at[i] = feed_value();
		}
		feed_out++;
		usleep(3000);
		mic_events(APR_SVC_ASM, 0, ASM_DATA_EVENT_READ_DONE_V2, token, done, 24);
	}
	return unused;
}

static pthread_t feeder;

static void
feed_start(void)
{
	feed_run = true;
	dsp_feed = true;
	feed_pos = 0;
	pthread_create(&feeder, NULL, the_dsp_feeds, NULL);
}

static void
feed_stop(void)
{
	feed_run = false;
	pthread_join(feeder, NULL);
}

/* level 3 in full: up, listened to for 3 s with the motor's tone, the level and the tone logged every half second, down */
static void
davinci_level_3_listens(void)
{
	set_up_for_level(3);
	mic_secs = 3;
	tap = 1;
	feed_start();
	CHECK(path_up(), "up: %s", log_text);
	CHECK(listen(false), "listened: %s", log_text);
	feed_stop();
	CHECK(logged("mic: LISTENING (AMIC1, ADC1, decimator 0, port 0xb037)") && logged("mic: for 3 s, a line every half second"), "said: %s", log_text);
	CHECK(logged("mic: t 0.5 s: 24000 frames (25 periods, 0 empty)") && logged("mic: t 1.0 s:") && logged("mic: t 2.5 s:"), "a line each half second: %s", log_text);
	CHECK(logged("MOTOR'S 175.5 Hz IS IN THE SAMPLES") && !logged("was NOT seen"), "the tap seen: %s", log_text);
	CHECK(*cell(MIC937_TX_MACRO + 0x400) == 0x24, "unmuted at the end: %#x", *cell(MIC937_TX_MACRO + 0x400));
	undo();
	CHECK(*cell(MIC937_TX_MACRO + 0x400) == 0 && !(swr.device_reg[4][0x3022] & 0xc0), "down");
}

/* the same without the motor: the verdict is that it was not seen */
static void
davinci_level_3_no_motor(void)
{
	set_up_for_level(3);
	mic_secs = 5;
	tap = 1;
	feed_motor = false;
	feed_start();
	CHECK(path_up(), "up");
	CHECK(listen(false), "listened: %s", log_text);
	feed_stop();
	CHECK(logged("the motor's 175.5 Hz was NOT seen") && !logged("IS IN THE SAMPLES"), "not seen: %s", log_text);
	undo();
}

/* a DSP that gives back nothing: 1.5 s and it stops, said; and the lines have no tap verdict without mic_tap */
static void
davinci_level_3_nothing_heard(void)
{
	set_up_for_level(3);
	mic_secs = 5;
	CHECK(path_up(), "up");
	CHECK(!listen(false) && logged("NO READ HAS COME BACK in 1.5 s") && !logged("175.5 Hz IS") && !logged("was NOT seen"), "stopped: %s", log_text);
	undo();
	CHECK(*cell(MIC937_TX_MACRO + 0x400) == 0, "down");
}

/* level 3 whole with mic_frame=0: up, all put back */
static void
davinci_level_3_frame_0(void)
{
	set_up_for_level(3);
	mic_frame = 0;
	CHECK(path_up(), "up: %s", log_text);
	/* (the one broadcast is the master's start-up one: SCP_INT_STATUS_MASK_1) */
	CHECK(swr.broadcasts == 1 && swr.ever_set[0xf][0x60] == 0 && swr.ever_set[0xf][0x70] == 0 && swr.device_reg[4][0x120] == 1 &&
	    (swr.device_reg[4][0x300e] & 0x80), "port and ADC on, no switch: %u broadcasts, %#x %#x",
	    swr.broadcasts, swr.device_reg[4][0x120], swr.device_reg[4][0x300e]);
	undo();
	CHECK(swr.device_reg[4][0x120] == 0 && swr.device_reg[4][0x130] == 0 && !(swr.device_reg[4][0x3022] & 0xc0) && *cell(SWR + 4) == 0, "all put back");
	CHECK(writes_elsewhere() == 0, "only the named places");
}

/* the 50 ms step fails (the codec stopped answering): said, and the run listens on, the DSP's reads counted, and fails at its end */
static void
davinci_level_3_failed_step_listens_on(void)
{
	set_up_for_level(3);
	mic_secs = 2;
	feed_start();
	CHECK(path_up(), "up: %s", log_text);
	swr.reads_unanswered = true;
	CHECK(!listen(false), "failed at its end");
	feed_stop();
	swr.reads_unanswered = false;
	CHECK(logged("the 50 ms step (the hold let go, the high-pass back) did not go through: listening on") && logged("the 150 ms step") == false,
	    "said: %s", log_text);
	CHECK(logged("mic: t 0.5 s: 24000 frames (25 periods, 0 empty)") && logged("mic: t 1.5 s:"), "and listened on: %s", log_text);
	undo();
	CHECK(*cell(MIC937_TX_MACRO + 0x400) == 0 && !(swr.device_reg[4][0x3022] & 0xc0), "down");
}

/* who may open the microphone (one_reader.h): the system's programs, one at a time, and root; no app */
static void
who_may_open(void)
{
	fake_uid = 501;
	fake_platform = 0;
	CHECK(mic_dev_open(0, 0, 0, NULL) == EPERM && !darwin_wants, "an app is refused, and nothing records");
	fake_platform = 1;
	CHECK(mic_dev_open(0, 0, 0, NULL) == 0 && darwin_wants, "the audio server opens it");
	CHECK(mic_dev_open(0, 0, 0, NULL) == 0, "and once more");
	fake_other_pid = fake_pid;      /* (alive still, as another asks) */
	fake_pid = 200;
	CHECK(mic_dev_open(0, 0, 0, NULL) == EBUSY, "another program meanwhile: busy");
	fake_other_pid = 0;             /* the first is gone without a close */
	CHECK(mic_dev_open(0, 0, 0, NULL) == 0, "once the first is gone it may");
	CHECK(mic_dev_close(0, 0, 0, NULL) == 0 && !darwin_wants && reader_pid == 0, "closed");
}

/* level 4: Darwin has the device open: the path up, the samples in the ring, the first lines said, down at the run's end */
static void
davinci_level_4(void)
{
	set_up_for_level(4);
	feed_start();
	running = true;
	darwin_wants = 1;
	{
		thread_t thread;

		CHECK(kernel_thread_start(mic_thread, NULL, &thread) == KERN_SUCCESS, "started");
	}
	EVENTUALLY(ring_written >= 3 * MIC_PERIOD_FRAMES, 4000, "frames reach the ring: %llu: %s", (unsigned long long)ring_written, log_text);
	CHECK(logged("THE MICROPHONE IS DARWIN'S (/dev/hakios-mic)") && logged("Darwin records (1): the path up") &&
	    logged("LISTENING (AMIC1, ADC1, decimator 0, port 0xb037)") && logged(", for Darwin"), "said: %s", log_text);
	CHECK(!logged("for 3 s, a line"), "no run length at level 4");
	EVENTUALLY(logged("mic: t 0.5 s:"), 4000, "the first line said: %s", log_text);
	/* the seventh half second and on: the old limit was six (a five-second recording's last four seconds said nothing) */
	EVENTUALLY(logged("mic: t 3.5 s:"), 6000, "every window of the recording said, not the first six: %s", log_text);
	CHECK(logged("mic: t 3.0 s:") && logged("dBFS (rms ") && logged("), peak ") && logged(" dBFS), mean "), "the level and the peak in dBFS: %s", log_text);
	CHECK((*cell(MIC937_TX_MACRO + 0x400) & 0x20) && (swr.device_reg[4][0x300e] & 0x80), "the path is up while Darwin records");
	darwin_wants = 0;
	EVENTUALLY(*cell(MIC937_TX_MACRO + 0x400) == 0 && !(swr.device_reg[4][0x3022] & 0xc0), 3000, "down when Darwin closes it: %s", log_text);
	CHECK(logged("Darwin's recording 1 ended"), "said: %s", log_text);
	the_run_ends();
	feed_stop();
	CHECK(asked(AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST) >= 1 && writes_elsewhere() == 0, "the vote given back, only the named places");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "nothing_after_the_run_ends", nothing_after_the_run_ends },
		{ "the_socs_pins", the_socs_pins }, { "the_socs_hctl", the_socs_hctl },
		{ "nothing_to_say_again", nothing_to_say_again }, { "the_run_said_again", the_run_said_again },
		{ "the_latest_lines_said_again", the_latest_lines_said_again }, { "the_dsps_answers", the_dsps_answers },
		{ "an_answer_of_its_own", an_answer_of_its_own }, { "the_votes", the_votes },
		{ "the_first_vote_refused", the_first_vote_refused }, { "the_link_up", the_link_up }, { "the_link_down", the_link_down },
		{ "reads_over_the_bus", reads_over_the_bus }, { "an_answer_for_another_read", an_answer_for_another_read },
		{ "a_full_fifo", a_full_fifo }, { "an_answer_a_while_after", an_answer_a_while_after }, { "no_answer_at_all", no_answer_at_all }, { "the_codec_found", the_codec_found }, { "the_codec_not_there", the_codec_not_there },
		{ "the_codec_set_up", the_codec_set_up }, { "the_codec_set_up_from_nothing", the_codec_set_up_from_nothing },
		{ "adc1_turned_on", adc1_turned_on }, { "the_codec_left_as_it_is", the_codec_left_as_it_is },
		{ "the_codec_does_not_take_it", the_codec_does_not_take_it }, { "the_ring_darwin_reads", the_ring_darwin_reads },
		{ "reads_at_the_edges", reads_at_the_edges }, { "the_dsps_read_events", the_dsps_read_events },
		{ "bolero_2_1", bolero_2_1 }, { "bolero_2_0", bolero_2_0 }, { "bolero_unknown", bolero_unknown },
		{ "decimator_filter_moved", decimator_filter_moved }, { "decimator_filter_in_place", decimator_filter_in_place },
		{ "an_unanswered_start_stopped", an_unanswered_start_stopped },
		{ "an_unanswered_clock_turned_off", an_unanswered_clock_turned_off },
		{ "an_unanswered_stream_closed", an_unanswered_stream_closed }, { "unanswered_handles_said", unanswered_handles_said },
		{ "darwins_bring_up_failed", darwins_bring_up_failed }, { "darwins_vote_unanswered", darwins_vote_unanswered },
		{ "reads_refused_after_the_first", reads_refused_after_the_first },
		{ "reads_unanswered_after_the_first", reads_unanswered_after_the_first },
		{ "decimator_filter_put_back", decimator_filter_put_back }, { "a_read_that_faults", a_read_that_faults },
		{ "mic937_arithmetic", mic937_arithmetic }, { "davinci_blocks", davinci_blocks },
		{ "another_board_gets_nothing", another_board_gets_nothing }, { "davinci_votes", davinci_votes },
		{ "davinci_vote_refused", davinci_vote_refused }, { "davinci_reset", davinci_reset },
		{ "davinci_reset_found_high", davinci_reset_found_high }, { "davinci_pins", davinci_pins },
		{ "davinci_pins_without_slew", davinci_pins_without_slew }, { "davinci_tx_clocks", davinci_tx_clocks },
		{ "davinci_master", davinci_master }, { "davinci_codec_by_id", davinci_codec_by_id },
		{ "davinci_codec_not_there", davinci_codec_not_there }, { "davinci_codec_look", davinci_codec_look },
		{ "davinci_supply", davinci_supply }, { "davinci_level_2", davinci_level_2 },
		{ "davinci_level_2_no_codec", davinci_level_2_no_codec },
		{ "mic937_listening_arithmetic", mic937_listening_arithmetic }, { "davinci_937_arguments", davinci_937_arguments },
		{ "davinci_937_codec_init", davinci_937_codec_init }, { "davinci_937_lax", davinci_937_lax },
		{ "davinci_937_bias_and_adc", davinci_937_bias_and_adc }, { "davinci_937_off_without_link", davinci_937_off_without_link },
		{ "davinci_937_datapath", davinci_937_datapath }, { "davinci_937_bank_does_not_switch", davinci_937_bank_does_not_switch },
		{ "davinci_937_fifo_jam_is_flushed", davinci_937_fifo_jam_is_flushed },
		{ "davinci_937_frame_registers_not_read", davinci_937_frame_registers_not_read },
		{ "davinci_937_codec_dead_after_the_switch", davinci_937_codec_dead_after_the_switch },
		{ "davinci_937_broadcast_not_finished", davinci_937_broadcast_not_finished }, { "davinci_937_frame_0", davinci_937_frame_0 },
		{ "davinci_937_no_div2", davinci_937_no_div2 },
		{ "davinci_level_3_frame_0", davinci_level_3_frame_0 },
		{ "davinci_level_3_failed_step_listens_on", davinci_level_3_failed_step_listens_on },
		{ "davinci_937_decimator", davinci_937_decimator }, { "davinci_937_decimator_adc2", davinci_937_decimator_adc2 },
		{ "davinci_937_decimator_found_at_150", davinci_937_decimator_found_at_150 }, { "davinci_937_dsp_port", davinci_937_dsp_port },
		{ "davinci_level_3_up_and_down", davinci_level_3_up_and_down }, { "davinci_level_3_stops_half_way", davinci_level_3_stops_half_way },
		{ "davinci_level_3_supply", davinci_level_3_supply }, { "davinci_level_3_without_adc", davinci_level_3_without_adc },
		{ "davinci_level_3_listens", davinci_level_3_listens }, { "davinci_level_3_no_motor", davinci_level_3_no_motor },
		{ "davinci_level_3_nothing_heard", davinci_level_3_nothing_heard }, { "davinci_level_4", davinci_level_4 }, { "who_may_open", who_may_open },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	board = "phone-keys";
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
