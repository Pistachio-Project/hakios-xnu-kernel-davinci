/*
 * The WCN3990 Bluetooth bring-up (drivers/board/bluetooth.c) itself, as a thread of the kernel runs it, against models of the
 * hardware: the serial engine and its FIFOs, the clock controller (halt bits, the vote register, the generator and its DFS
 * table), the pins, and a controller that answers H4 commands the way Qualcomm's does. RPMh's regulator helpers are stubs that
 * write down what they are asked. These are register-traffic checks, not evidence that a physical controller answers.
 * One scenario a process.
 *
 *   bluetooth_driver_test SCENARIO      (no argument: the list)
 */
#include <errno.h>
#include <unistd.h>
#include "fakekernel.h"
volatile uint32_t hakios_screen_dark;      /* backlight.c's: the link threads, the UFS watcher and the bridge read it */
#include "board/board.h"
#include "tlmm_model.h"

static const struct hakios_board *b;
static uint32_t engine[0x1000], gcc_regs[0x60000 / 4];
static unsigned unexpected, se_reads_off, rcg_writes, se_writes, gcc_writes, rpmh_calls, mappings;
static bool clocks_off_until_voted, wrong_protocol, silent, dfs, rail_busy_once, no_files, reset_after_nvm_silent;
static bool block_on_getver, blocked, release_thread, no_address;
static bool needs_pulse, cts_blocks, deaf;       /* the chip is silent until OFF at 2400 baud and ON at 115200 baud; flow control stops the UART's TX (CTS high) */
static bool seg_refuse, seg_silent;                    /* the patch's last segment refused (result 1); never answered */
static bool os16, seg_cc, chatty, addr_vendor, real_files_on;      /* the engine samples 16 times a bit, not 32; segments answered by Command Complete; the chip answers segments it was told to skip; the address write answered by a vendor event only; the phone's own files */
static const char *fail_rail;
/* the baud scenarios: the chip's own UART rate (what it hears and speaks), what a 0xfc48 does, the SoC debug log (ACL handle 0x2edc, logs/020117-run.log) */
static unsigned chip_rate = 115200, baud_cmds, last_baud_code = 0xffff, logging_offs, log_packets_sent, nvm_baud_after, hunt_rate;
static bool baud_moves, baud_lost, logs_on, logs_stubborn, logs_after_nvm, moves_at_nvm;

#define TSE_BASE 0x88c000u
#define TWRAP_BASE 0x8c0000u
#define THALT0 0x17004u
#define THALT1 0x17008u
#define THALT2 0x173c0u
#define TRCG 0x173c4u
#define TVOTE_REG 0x5200cu
#define TVOTE_BITS ((1u << 9) | (1u << 8) | (1u << 6) | (1u << 7) | (1u << 13))
#define PRE_VOTE (1u << 30)

/* the engine's clock as the model's generator registers make it (parent x 2 / (hid + 1) x m / n; the parents the phone's GPLL0 gives: 300 MHz the even output, 600 MHz) */
static uint32_t gcc_regs_peek(unsigned reg);
static uint32_t
model_source(void)
{
	uint32_t cfg = gcc_regs_peek(TRCG + 4), m = gcc_regs_peek(TRCG + 8), nreg = gcc_regs_peek(TRCG + 12);
	unsigned parent = (cfg >> 8) & 7, hid = cfg & 0x1f, mode = (cfg >> 12) & 3;
	uint64_t rate = parent == 6 ? 300000000ull : parent == 1 ? 600000000ull : 19200000ull;
	uint32_t n = ((~nreg) & 0xffff) + (m & 0xffff);

	if (gcc_regs_peek(TRCG + 0x14) & 1) {
		return 7372800;                 /* DFS mode: the level the table has for it (the scenarios' table is 7.3728 MHz at the level asked for) */
	}
	if (hid) {
		rate = rate * 2 / (hid + 1);
	}
	if (mode && n) {
		rate = rate * (m & 0xffff) / n;
	}
	return (uint32_t)rate;
}

static int failures;
extern char log_text[];
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* what RPMh was asked, in order */
static char rail_log[32][40];
static unsigned rail_count;

static void
rail_note(const char *what, const char *res, unsigned mv)
{
	if (rail_count < 32) {
		snprintf(rail_log[rail_count++], sizeof(rail_log[0]), "%s %s %u", what, res, mv);
	}
}

static bool
rail_was(const char *text)
{
	for (unsigned i = 0; i < rail_count; i++) {
		if (!strcmp(rail_log[i], text)) {
			return true;
		}
	}
	return false;
}

static int
rail_index(const char *text)
{
	for (unsigned i = 0; i < rail_count; i++) {
		if (!strcmp(rail_log[i], text)) {
			return (int)i;
		}
	}
	return -1;
}

static unsigned busy_given;

int
hakios_rpmh_vreg_set(const char *res, unsigned mv)
{
	rpmh_calls++;
	if (rail_busy_once && busy_given++ == 0) {
		return EBUSY;
	}
	if (fail_rail != NULL && !strcmp(res, fail_rail)) {
		rail_note("FAILED", res, mv);
		return EIO;
	}
	rail_note("set", res, mv);
	return 0;
}

int
hakios_rpmh_vreg_off(const char *res)
{
	rpmh_calls++;
	rail_note("off", res, 0);
	return 0;
}

int
hakios_rpmh_rfclk_enable(const char *res)
{
	chip_rate = 115200;             /* a powered chip starts at 115200 (what a power cycle makes of baud_lost) */
	rpmh_calls++;
	rail_note("rfclk", res, 0);
	return 0;
}

/* ---- the controller ------------------------------------------------------------------------------------------ */

static uint8_t tx[400], rx[65536];
static unsigned tx_size, rx_size, rx_pos;
static unsigned reset_count, resets_after_nvm, pulses, loopbacks, getvers, segments_seen, scans_on, inquiries, event_masks, reads, writes_addr;
static uint8_t last_pulse;
/* the baud probe's models: transfers that take the time their bits do (at the baud the divider and the engine's true oversampling make), a receive FIFO that
 * gets its bytes when the chip has sent them, the chip's own line (what it sends bit by bit, at ITS baud rate) on the RX pin, and an engine that misreads the
 * chip (one byte of 0x80) when its receiver's baud rate is not the chip's */
static bool tx_timing, probe_parked_ok = true;
static unsigned model_os = 32, chip_baud, probe_loopbacks;      /* the engine's true oversampling: the phone's measures 32 (logs/011500-run.log); os16 scenarios run a 16x one */
static uint64_t done_at, rx_avail_at, wave_start;
static bool pending_done;
static uint8_t wave[16];
static unsigned wave_n;
/* the power pulses as the chip's pin saw them: the byte, the baud rate the divider made (at the engine's true oversampling: 32 on the phone),
 * whether the UART's CTS was ignored; and what the engine had done by then */
static struct { uint8_t byte; unsigned baud; bool cts_ignored, rts_held; } pulse_log[16];
static unsigned pulse_n, starts, starts_at_on, starts_at_first_reset, heard_asleep, first_reset_baud;
static int first_reset_cts_ignored = -1;
static uint32_t first_reset_rfr = 0xdeadu;
static bool armed, awake;
static uint8_t wire_address[6] = { 0x39, 0x90, 0x21, 0x64, 0x07, 0x00 };       /* the NVM's default, as the controller says it */
static uint8_t written_address[6];                                             /* what the 0xfc14 command carried */
static unsigned garbled;                         /* commands sent at a true rate that is not 115200: not understood */
static uint16_t chip_patch = 1;                 /* the patch version it says: the ROM's 1, the patch file's once the patch is in */
static unsigned seg_acks, strays_sent, version_asks, resets_after_write;
static uint8_t patch_got[262144], nvm_got[16384];
static unsigned patch_have, nvm_have, which_file;
static uint32_t patch_size, nvm_size;
static bool nvm_done;

static void
queue(const uint8_t *p, unsigned n)
{
	if (rx_pos == rx_size) {
		rx_pos = rx_size = 0;
	}
	CHECK(rx_size + n <= sizeof(rx), "rx queue");
	memcpy(rx + rx_size, p, n);
	rx_size += n;
}

static void
complete(uint16_t op, const uint8_t *params, unsigned n)
{
	uint8_t e[260] = { 4, 0x0e, (uint8_t)(4 + n), 1, (uint8_t)op, (uint8_t)(op >> 8), 0 };

	memcpy(e + 7, params, n);
	queue(e, 7 + n);
}

static void
status_only(uint16_t op, uint8_t status)
{
	complete(op, (uint8_t[]){ 0 }, 0);
	rx[rx_size - 1] = status;
}

/* one SoC debug log packet as the phone's chip sent the first one (logs/020117-run.log): H4 ACL, handle 0x2edc, 493 bytes, the first of them as logged, the
 * rest made of what the log showed (a 0x04 among them: the driver must not take it for an event) */
static const uint8_t *
log_packet(void)
{
	static uint8_t pkt[5 + 493];
	static const uint8_t seen[] = { 0xe9, 0x01, 0x00, 0x00, 0x0a, 0xff, 0x20, 0x04, 0x01, 0x00, 0x9b, 0x07, 0x00, 0x80, 0x14, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff, 0xff,
	    0xff, 0xff, 0x04, 0x22, 0x49, 0x09, 0x00, 0x0e, 0x00 };

	if (pkt[0] == 0) {
		pkt[0] = 2;
		pkt[1] = 0xdc;
		pkt[2] = 0x2e;
		pkt[3] = 0xed;
		pkt[4] = 0x01;
		for (unsigned i = 0; i < 493; i++) {
			pkt[5 + i] = i < sizeof(seen) ? seen[i] : (uint8_t)(i % 7 == 0 ? 0x04 : i % 3 == 0 ? 0xff : 0x00);
		}
	}
	return pkt;
}

static void
peer(void)
{
	uint16_t op;

	if (engine[0x22c / 4] & 1) {
		loopbacks++;
		if (tx_timing) {
			probe_loopbacks++;
			/* the TX pin parked: a plain output, high (function 0, output bit, pull up), so that the loopback puts nothing on the chip's line */
			if ((model.cfg[40] & 0x3c) != 0 || !(model.cfg[40] & (1u << 9)) || !(model.io[40] & 2)) {
				probe_parked_ok = false;
			}
		}
		queue(tx, tx_size);
		return;
	}
	if (tx_size == 1) {
		unsigned div = engine[0x48 / 4] >> 4, baud = div ? model_source() / (div * model_os) : 0;

		pulses++;
		last_pulse = tx[0];
		if (pulse_n < 16) {
			pulse_log[pulse_n].byte = tx[0];
			pulse_log[pulse_n].baud = baud;
			pulse_log[pulse_n].cts_ignored = (engine[0x25c / 4] & 2) != 0;
			pulse_log[pulse_n].rts_held = engine[0x2ac / 4] == ((1u << 31) | (1u << 1));    /* manual RFR, not ready */
			pulse_n++;
		}
		if (tx[0] == 0xc0 && baud == 2400) {
			armed = true;
			awake = false;
			if (baud_lost) {
				chip_rate = 115200;     /* the OFF pulse resets the chip's baud (the power-off the driver now does through the pulses) */
			}
		} else if (tx[0] == 0xfc && baud == 115200 && armed && !deaf && (engine[0x25c / 4] & 2)) {
			static const uint8_t first_byte[] = { 0 };       /* the single 0x00 the chip sends once it is up */

			awake = true;
			starts_at_on = starts;
			queue(first_byte, 1);
			tlmm_model_line(38, true);        /* it drives its RTS, the engine's CTS */
		}
		return;
	}
	if (tx[0] != 1 || tx_size < 4) {
		return;
	}
	if (needs_pulse && !awake) {
		heard_asleep++;
		return;
	}
	if (!tx_timing) {
		/* the chip's ROM listens at 115200 only: a command the engine sends at another true rate (its divider at the model's real oversampling) is noise to it */
		unsigned div = engine[0x48 / 4] >> 4, baud = div ? model_source() / (div * model_os) : 0;

		if (baud * 100 < chip_rate * 97 || baud * 100 > chip_rate * 103) {
			garbled++;
			return;
		}
		if (logs_on) {
			queue(log_packet(), 5 + 493);       /* the controller's debug log comes before whatever it answers */
			log_packets_sent++;
		}
	}
	op = (uint16_t)(tx[1] | tx[2] << 8);
	if (op == 0xfc00 && tx[4] == 0x1e) {
		/* a segment: kept by file; the patch is answered at its last segment only (download mode 3; mode 1 with a chatty chip that
		 * sends a Command Complete for the others too), the configuration at each. Linux's answer: the vendor event 04 ff 03 00 04 00
		 * (rtype EDL_TVL_DNLD_RES_EVT), or a Command Complete of 0xfc00 with the sub-code. */
		unsigned length = tx[5];
		bool last, answer = true, patch_last = false;
		static const uint8_t yes[] = { 4, 0xff, 3, 0, 4, 0 }, yes_cc[] = { 4, 0x0e, 5, 1, 0x00, 0xfc, 0, 0x1e };
		static const uint8_t cc_chatter[] = { 4, 0x0e, 5, 1, 0x00, 0xfc, 0, 0x1e };

		CHECK(tx[3] == 2 + length && tx_size == 6u + length && length <= 243, "a segment as the controller takes it");
		segments_seen++;
		if (which_file == 0) {
			CHECK(patch_have + length <= sizeof(patch_got), "patch bounds");
			memcpy(patch_got + patch_have, tx + 6, length);
			patch_have += length;
			last = patch_have >= patch_size;
			which_file += last;
			answer = last;
			if (!last && chatty) {
				strays_sent++;
				queue(cc_chatter, sizeof(cc_chatter));
			}
			if (last && !seg_refuse && !seg_silent) {
				chip_patch = (uint16_t)(patch_got[4 + 16] | patch_got[4 + 17] << 8);
			}
			patch_last = last;
		} else {
			CHECK(nvm_have + length <= sizeof(nvm_got), "nvm bounds");
			memcpy(nvm_got + nvm_have, tx + 6, length);
			nvm_have += length;
			if (nvm_have >= nvm_size) {
				nvm_done = true;
			}
		}
		if (answer && patch_last && seg_silent) {
			return;
		}
		if (answer && patch_last && seg_refuse) {
			static const uint8_t no[] = { 4, 0xff, 3, 0, 4, 1 };

			queue(no, sizeof(no));
			return;
		}
		if (answer) {
			seg_acks++;
			if (seg_cc) {
				queue(yes_cc, sizeof(yes_cc));
			} else {
				queue(yes, sizeof(yes));
			}
		}
		return;
	}
	if (op == 0xfc00 && tx[4] == 0x19) {
		/* what the phone's WCN3998-class chip says (logs/011500-run.log): product 0xa, patch 1, ROM 0x201, SoC id 0x40020140; the file names go by the
		 * ROM version (21), not the SoC id */
		uint8_t v[] = { 4, 0xff, 14, 0, 2, 0x0a, 0, 0, 0, 0x01, 0, 0x01, 0x02, 0x40, 0x01, 0x02, 0x40 };

		v[9] = (uint8_t)chip_patch;
		v[10] = (uint8_t)(chip_patch >> 8);
		getvers++;
		version_asks++;
		if (block_on_getver) {
			blocked = true;
			while (!release_thread) {
				usleep(1000);
			}
		}
		queue(v, sizeof(v));
		return;
	}
	switch (op) {
	case 0x0c03:
		if (!reset_count) {
			starts_at_first_reset = starts;
			first_reset_baud = engine[0x48 / 4] >> 4;
			first_reset_cts_ignored = (engine[0x25c / 4] & 2) != 0 ? 1 : 0;
			first_reset_rfr = engine[0x2ac / 4];
		}
		reset_count++;
		if (silent) {
			return;
		}
		if (tx_timing) {
			/* the chip's answer goes out on its line at its baud rate, 600 us after the command; the engine reads it only when its receiver runs at that rate */
			unsigned rx_div = engine[0x4c / 4] >> 4, rx_baud = rx_div ? model_source() / (rx_div * model_os) : 0;
			uint64_t start = done_at + 600000;

			status_only(op, 0);
			memcpy(wave, rx + rx_size - 7, 7);
			wave_n = 7;
			wave_start = start;
			rx_avail_at = start + 7ull * 10 * 1000000000ull / chip_baud;
			if (rx_baud * 100 < chip_baud * 95 || rx_baud * 100 > chip_baud * 105) {
				rx_size -= 7;
				queue((const uint8_t[]){ 0x80 }, 1);
			}
			return;
		}
		if (nvm_done && !writes_addr) {
			resets_after_nvm++;
			if (moves_at_nvm && resets_after_nvm == 1) {
				/* the configuration takes effect at the reset: the controller goes to the baud its tag 17 says (or the scenario's own) */
				static const unsigned rates[] = { 115200, 57600, 38400, 19200, 9600, 230400, 250000, 460800, 500000, 720000, 921600, 1000000, 1250000, 2000000, 3000000,
				    4000000, 1600000, 3200000, 3500000 };
				unsigned code = nvm_got[real_files_on ? 57 : 40];

				nvm_baud_after = code;
				chip_rate = hunt_rate ? hunt_rate : code < sizeof(rates) / sizeof(rates[0]) ? rates[code] : 115200;
			}
			if (reset_after_nvm_silent) {
				return;
			}
			if (chatty && resets_after_nvm == 1) {
				queue((const uint8_t[]){ 0xfd }, 1);    /* a chatty chip: an in-band sleep byte before the answer (passed over, not a failure) */
			}
		}
		if (writes_addr) {
			resets_after_write++;
		}
		status_only(op, 0);
		if (logs_after_nvm && nvm_done && !writes_addr && resets_after_nvm == 1) {
			logs_on = true;         /* the log starts with the patch and the configuration in */
		}
		return;
	case 0xfc17:
		CHECK(tx_size == 6 && tx[3] == 2 && tx[4] == 0x14 && tx[5] == 0, "the logging-off command: 0xfc17, 14 00");
		logging_offs++;
		if (logs_stubborn) {
			return;
		}
		logs_on = false;
		{
			static const uint8_t cc[] = { 4, 0x0e, 5, 1, 0x17, 0xfc, 0, 0x14 };

			queue(cc, sizeof(cc));
		}
		return;
	case 0xfc48:
		CHECK(tx_size == 5 && tx[3] == 1, "the baud command: one parameter");
		baud_cmds++;
		last_baud_code = tx[4];
		CHECK(engine[0x2ac / 4] == 0, "RFR is not held while the baud command is answered (the chip's answer is cut and it is lost): %#x", engine[0x2ac / 4]);
		if (baud_moves) {
			static const unsigned rates[] = { 115200, 57600, 38400, 19200, 9600, 230400, 250000, 460800, 500000, 720000, 921600, 1000000, 1250000, 2000000, 3000000,
			    4000000, 1600000, 3200000, 3500000 };

			chip_rate = tx[4] < sizeof(rates) / sizeof(rates[0]) ? rates[tx[4]] : 115200;
			if (baud_lost) {
				chip_rate = 4800;
			}
		}
		return;
	case 0x1001:
		reads++;
		complete(op, (uint8_t[]){ 9, 0x34, 0x12, 9, 0x1d, 0, 0x78, 0x56 }, 8);
		return;
	case 0x1009: {
		complete(op, wire_address, 6);
		return;
	}
	case 0xfc14:
		CHECK(tx_size == 10 && tx[3] == 6, "write address: six bytes");
		memcpy(written_address, tx + 4, 6);
		for (unsigned i = 0; i < 6; i++) {
			wire_address[i] = tx[4 + 5 - i];        /* the chip takes it high byte first (Linux's baswap) and keeps it as HCI has it */
		}
		writes_addr++;
		if (addr_vendor) {
			static const uint8_t vse[] = { 4, 0xff, 2, 0x14, 0 };       /* (Linux waits for a vendor event here; its content is not known) */

			queue(vse, sizeof(vse));
		} else {
			status_only(op, 0);
		}
		return;
	case 0x0c01:
		event_masks++;
		CHECK(tx_size == 12 && (tx[4 + 7] & 0x20), "the event mask has the LE meta bit");
		status_only(op, 0);
		return;
	case 0x200c:
		status_only(op, 0);
		if (tx[4] == 1) {
			/* a device: ADV_IND, 11:22:33:44:55:66, flags and the name "Hi", -60 dBm; and another without a name */
			static const uint8_t r1[] = { 4, 0x3e, 0, 2, 1, 0, 1, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 7, 2, 1, 6, 3, 9, 'H', 'i', 0xc4 };
			static const uint8_t r2[] = { 4, 0x3e, 0, 2, 1, 0, 1, 1, 2, 3, 4, 5, 6, 0, 0xb0 };
			uint8_t e[32];

			scans_on++;
			memcpy(e, r1, sizeof(r1));
			e[2] = (uint8_t)(sizeof(r1) - 3);
			queue(e, sizeof(r1));
			memcpy(e, r2, sizeof(r2));
			e[2] = (uint8_t)(sizeof(r2) - 3);
			queue(e, sizeof(r2));
		}
		return;
	case 0x0401: {
		static const uint8_t st[] = { 4, 0x0f, 4, 0, 1, 1, 4 };
		static const uint8_t res[] = { 4, 0x22, 15, 1, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 1, 0, 1, 2, 3, 0, 0, (uint8_t)-50 };
		static const uint8_t end[] = { 4, 0x01, 1, 0 };

		inquiries++;
		queue(st, sizeof(st));
		queue(res, sizeof(res));
		queue(end, sizeof(end));
		return;
	}
	default:
		status_only(op, 0);
		return;
	}
}

/* ---- the registers --------------------------------------------------------------------------------------------- */

/* The engine's packing as the hardware applies it (qcom-geni-se.c: start index [9:5], direction [4] down when set, length - 1 [3:1]), the wire
 * sending each character low bit first: character I of a TX FIFO word is the bits its vector names, and a received character goes into the RX
 * word at the bits its vector names. A packing that starts at bit 7 counting up shifts every byte by seven bits, as on the phone. */
static uint32_t
packing_vector(unsigned cfg_reg, unsigned i)
{
	return (engine[(cfg_reg + (i / 2) * 4) / 4] >> (10 * (i % 2))) & 0x3ff;
}

static uint8_t
packing_out(uint32_t word, uint32_t v)
{
	int start = (int)((v >> 5) & 0x1f), down = (v >> 4) & 1, len = (int)((v >> 1) & 7) + 1;
	uint8_t c = 0;

	for (int k = 0; k < len; k++) {
		int bit = down ? start - k : start + k;

		if (bit >= 0 && bit < 32 && ((word >> bit) & 1)) {
			c |= (uint8_t)(1u << k);
		}
	}
	return c;
}

static uint32_t
packing_in(uint8_t c, uint32_t v)
{
	int start = (int)((v >> 5) & 0x1f), down = (v >> 4) & 1, len = (int)((v >> 1) & 7) + 1;
	uint32_t word = 0;

	for (int k = 0; k < len; k++) {
		int bit = down ? start - k : start + k;

		if (bit >= 0 && bit < 32 && ((c >> k) & 1)) {
			word |= 1u << bit;
		}
	}
	return word;
}

static uint32_t
gcc_regs_peek(unsigned reg)
{
	return gcc_regs[reg / 4];
}

/* a byte of the chip's as the engine's receiver reads it: whole when the receiver runs at the chip's baud (3 percent), 0x00 (a framing error's word) when not */
static uint8_t
rx_byte(void)
{
	uint8_t c = rx[rx_pos++];

	if (!tx_timing) {
		unsigned rdiv = engine[0x4c / 4] >> 4, hb = rdiv ? model_source() / (rdiv * model_os) : 0;

		if (hb * 100 < chip_rate * 97 || hb * 100 > chip_rate * 103) {
			return 0;
		}
	}
	return c;
}

static bool
voted(void)
{
	return (gcc_regs[TVOTE_REG / 4] & TVOTE_BITS) == TVOTE_BITS;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if ((address >= TSE_BASE && address < TSE_BASE + 0x4000) || address == TWRAP_BASE + 4) {
		if (clocks_off_until_voted && !voted()) {
			se_reads_off++;
		}
	}
	if (address >= TSE_BASE && address < TSE_BASE + 0x4000) {
		unsigned reg = (unsigned)(address - TSE_BASE);

		if (reg == 0x68) {
			return wrong_protocol ? 0x100 : 0x200;
		}
		if (reg == 0x610 && pending_done && mach_absolute_time() >= done_at) {
			engine[0x610 / 4] |= 1;
			pending_done = false;
		}
		if (reg == 0x804 && tx_timing && mach_absolute_time() < rx_avail_at) {
			return 0;
		}
		if (reg == 0x804) {
			unsigned left = rx_size - rx_pos, valid = left % 4;

			return left ? (left + 3) / 4 | (1u << 31) | (valid << 28) : 0;
		}
		if (reg == 0x780) {
			uint32_t word = 0;

			for (unsigned j = 0; j < 4 && rx_pos < rx_size; j++) {
				word |= packing_in(rx_byte(), packing_vector(0x284, j));
			}
			return word;
		}
		if (reg == 0x800) {
			return 0;
		}
		return engine[reg / 4];
	}
	if (address == TWRAP_BASE + 4) {
		return 0x20050000;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);

		if (clocks_off_until_voted && !voted() && (reg == THALT0 || reg == THALT1 || reg == THALT2)) {
			return 1u << 31;
		}
		return gcc_regs[reg / 4];
	}
	if (address >= model.base && address < model.base + hakios_tlmm_span(b)) {
		uint32_t value = tlmm_model_rd(address);

		if (wave_n && address == model.base + model.at[41] + 4) {
			/* the chip's line: high when idle, then the bytes of its answer, start bit low, eight data bits low bit first, stop bit high */
			uint64_t now = mach_absolute_time();
			unsigned level = 1;

			if (now >= wave_start) {
				uint64_t index = (now - wave_start) * chip_baud / 1000000000ull;

				if (index < wave_n * 10ull) {
					unsigned bit = (unsigned)(index % 10);

					level = bit == 0 ? 0 : bit == 9 ? 1 : (wave[index / 10] >> (bit - 1)) & 1;
				}
			}
			value = (value & ~1u) | level;
		}
		return value;
	}
	unexpected++;
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (address >= TSE_BASE && address < TSE_BASE + 0x4000) {
		unsigned reg = (unsigned)(address - TSE_BASE);

		se_writes++;
		if (reg == 0x618) {
			engine[0x610 / 4] &= ~value;
		} else if (reg == 0x648) {
			engine[0x640 / 4] &= ~value;
		} else if (reg == 0x600) {
			CHECK(value == 1u << 27, "UART TX opcode");
			tx_size = 0;
		} else if (reg == 0x604) {
			engine[0x610 / 4] |= value == 1u << 2 ? 1u << 4 : 1u << 5;
		} else if (reg == 0x630) {
			starts++;
			engine[reg / 4] = value;
		} else if (reg == 0x700) {
			for (unsigned i = 0; i < 4 && tx_size < engine[0x270 / 4]; i++) {
				CHECK(tx_size < sizeof(tx), "TX buffer bounds");
				if (tx_size < sizeof(tx)) {
					tx[tx_size++] = packing_out(value, packing_vector(0x260, i));
				}
			}
			if (tx_size == engine[0x270 / 4]) {
				if (cts_blocks && !(engine[0x25c / 4] & 2)) {
					return;           /* CTS says no: the bytes stay in the FIFO and the engine never says done */
				}
				if (tx_timing) {
					unsigned div = engine[0x48 / 4] >> 4, baud = div ? model_source() / (div * model_os) : 1;

					done_at = mach_absolute_time() + (uint64_t)tx_size * 10 * 1000000000ull / baud;
					pending_done = true;             /* the engine says done when the bits have gone out */
					if (engine[0x22c / 4] & 1) {
						rx_avail_at = done_at;
					}
				} else {
					engine[0x610 / 4] = 1;
				}
				peer();
			}
		} else {
			engine[reg / 4] = value;
		}
		return;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);

		gcc_writes++;
		if (reg == TVOTE_REG) {
			gcc_regs[reg / 4] = value;
		} else if (reg >= TRCG && reg <= TRCG + 16) {
			rcg_writes++;
			gcc_regs[reg / 4] = reg == TRCG ? value & ~1u : value;
		} else {
			unexpected++;
		}
		return;
	}
	if (address >= model.base && address < model.base + hakios_tlmm_span(b)) {
		tlmm_model_wr(address, value);
		return;
	}
	unexpected++;
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { mappings++; return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { mappings++; return phys; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/bluetooth.c"

/* the carrier's wake-up (iokit side) and the interrupt controller: no interrupt here, so the driver polls */
void (*bt_host_kick)(void);
volatile uint32_t bt_host_kicked;
uint32_t bt_host_idle_ms = 5;
kern_return_t gic_v3_spi_attach(uint32_t intid __unused, bool edge __unused, void (*handler)(void *, uint32_t) __unused,
    void *context __unused) { return KERN_FAILURE; }
void gic_v3_spi_detach(uint32_t intid __unused) { }

/* ---- level 4's bridge: board_bt_start as a fake that keeps what the driver hands over (the real one is board/bt_host.c, tested by bt_host_test) ---- */

static struct board_bt_controller given;        /* what the driver handed over (a copy) */
static uint8_t given_address[6];                /* the address it said the service is to publish */
static unsigned bridge_starts;
static int bridge_mode;                         /* 0: takes it; 1: refuses (ENOMEM); 2: EAGAIN twice (IOKit not up), then takes it */

int
board_bt_start(const struct board_bt_controller *controller)
{
	bridge_starts++;
	if (bridge_mode == 1) {
		return ENOMEM;
	}
	if (bridge_mode == 2 && bridge_starts <= 2) {
		return EAGAIN;
	}
	given = *controller;
	if (controller->address != NULL) {
		memcpy(given_address, controller->address, 6);
	}
	return 0;
}

/* the RAM disks' files: the phone's chip's two, made here in the real files' shapes -- or, in the scenario that has BT_FW_DIR, the phone's own */
static uint8_t patch_file[262144], nvm_file[16384];

static uint32_t
make_nvm(uint8_t *f)
{
	uint8_t *p = f + 8, *records = p;
	static const struct { unsigned tag, length; uint8_t data[9]; } r[] = {
		{ 2, 6, { 0x00, 0x07, 0x64, 0x21, 0x90, 0x39 } }, { 17, 9, { 0x82, 0x01, 0x11, 0x08, 0x04, 0x0a, 0x28, 0x02, 0x15 } },
		{ 27, 1, { 0x01 } }, { 32, 2, { 0x04, 0x74 } },
	};

	for (unsigned i = 0; i < 4; i++) {
		p[0] = (uint8_t)r[i].tag;
		p[1] = 0;
		p[2] = (uint8_t)r[i].length;
		p[3] = 0;
		memset(p + 4, 0, 8);
		memcpy(p + 12, r[i].data, r[i].length);
		p += 12 + r[i].length;
	}
	uint32_t body = (uint32_t)(p - records), word = 2u | body << 8;

	memcpy(f + 4, &word, 4);
	word = 3u | 20u << 8;
	memcpy(p, &word, 4);
	memset(p + 4, 0x5a, 20);
	p += 24;
	word = 4u | (uint32_t)(p - f - 4) << 8;
	memcpy(f, &word, 4);
	return (uint32_t)(p - f);
}

const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	(void)disk_out;
	if (no_files || strcmp(dir, "fw") != 0) {
		return NULL;
	}
	if (!strcmp(name, "crbtfw21.tlv")) {
		*size = patch_size;
		return patch_file;
	}
	if (!strcmp(name, "crnv21.bin")) {
		*size = nvm_size;
		return nvm_file;
	}
	return NULL;
}

static bool
test_address(uint8_t *out)
{
	static const uint8_t a[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

	if (no_address) {
		return false;
	}
	memcpy(out, a, 6);
	return true;
}

/* BT_FW_DIR/NAME read into BUF (SIZE bytes at most): its size, 0 when there is none */
static uint32_t
read_real(const char *name, uint8_t *buf, uint32_t room)
{
	const char *dir = getenv("BT_FW_DIR");
	char path[512];
	FILE *f;
	size_t got;

	if (dir == NULL) {
		return 0;
	}
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "rb");
	if (f == NULL) {
		return 0;
	}
	got = fread(buf, 1, room, f);
	fclose(f);
	return (uint32_t)got;
}

static void
setup(const char *board_name)
{
	board = board_name;
	b = hakios_board();
	tlmm_model_at(b ? b->pins.tlmm : 0);
	if (b) {
		model.pins = hakios_tlmm_pins(b);
		for (unsigned i = 0; i < model.pins; i++) {
			model.at[i] = hakios_tlmm_offset(b, i);
		}
	}
	for (unsigned i = 0; i < 4; i++) {
		model.cfg[38 + i] = 0x11 + i;           /* what the boot left on the pins */
	}
	gcc_regs[TVOTE_REG / 4] = PRE_VOTE | (1u << 9);          /* one of ours already voted by somebody else */
	gcc_regs[1] = 31;                                      /* GPLL0: L 31, fraction 0x4000: 19.2 MHz x 31.25 = 600 MHz */
	gcc_regs[0x38 / 4] = 0x4000;
	gcc_regs[0xc / 4] = 0x102;                             /* the even output on, post divider 2 (field 1): 300 MHz */
	gcc_regs[0x52000 / 4] = 1;
	gcc_regs[TRCG / 4 + 1] = 0x105;
	gcc_regs[TRCG / 4 + 2] = 7;
	gcc_regs[TRCG / 4 + 3] = 8;
	gcc_regs[TRCG / 4 + 4] = 9;
	engine[0xe24 / 4] = (32u << 24) | (16u << 16);
	engine[0xe28 / 4] = (32u << 24) | (16u << 16);
	patch_size = 1000;
	for (uint32_t k = 0; k < patch_size; k++) {
		patch_file[k] = (uint8_t)(k * 7 + 1);
	}
	patch_file[0] = 1;
	patch_file[1] = (uint8_t)((patch_size - 4) & 0xff);
	patch_file[2] = (uint8_t)((patch_size - 4) >> 8);
	patch_file[3] = 0;
	patch_file[4 + 10] = 3;                 /* download mode: neither answered but the last */
	patch_file[4 + 12] = 0x0a;
	patch_file[4 + 13] = 0;
	patch_file[4 + 14] = 0x01;
	patch_file[4 + 15] = 0x02;
	patch_file[4 + 16] = 2;
	patch_file[4 + 17] = 0;
	nvm_size = make_nvm(nvm_file);
	address_source = test_address;
	if (real_files_on) {
		patch_size = read_real("crbtfw21.tlv", patch_file, sizeof(patch_file));
		nvm_size = read_real("crnv21.bin", nvm_file, sizeof(nvm_file));
	}
}

/* the DFS table of the clock generator: level LEVEL is 7.3728 MHz (or none, in the scenario that has no such level) */
static void
dfs_table_set(int level)
{
	gcc_regs[(TRCG + 0x14) / 4] = 1;
	for (int i = 0; i < 8; i++) {
		gcc_regs[(TRCG + 0x1c + 4 * i) / 4] = 0;                 /* the crystal */
	}
	if (level >= 0) {
		gcc_regs[(TRCG + 0x1c + 4 * level) / 4] = 1 | (6 << 8) | (2 << 12);
		gcc_regs[(TRCG + 0x5c + 4 * level) / 4] = 384;
		gcc_regs[(TRCG + 0x9c + 4 * level) / 4] = (~(15625u - 384)) & 0xffff;
	}
}

static void
run(unsigned seconds)
{
	hakios_bluetooth_init();
	for (unsigned i = 0; i < seconds * 1000 && !logged("bt-wcn: done"); i++) {
		usleep(1000);
	}
	CHECK(logged("bt-wcn: done"), "worker finished: %s", log_text);
}

/* everything the run touched is as it was found: the votes, the generator, the pins, the engine's clocks */
static void
put_back(void)
{
	CHECK(gcc_regs[TVOTE_REG / 4] == (PRE_VOTE | (1u << 9)), "the vote register as found (the one vote of someone else kept): %#x",
	    gcc_regs[TVOTE_REG / 4]);
	CHECK(gcc_regs[TRCG / 4 + 1] == 0x105 && gcc_regs[TRCG / 4 + 2] == 7 && gcc_regs[TRCG / 4 + 3] == 8 && gcc_regs[TRCG / 4 + 4] == 9,
	    "the generator as found: %#x %#x %#x %#x", gcc_regs[TRCG / 4 + 1], gcc_regs[TRCG / 4 + 2], gcc_regs[TRCG / 4 + 3], gcc_regs[TRCG / 4 + 4]);
	for (unsigned i = 0; i < 4; i++) {
		CHECK(model.cfg[38 + i] == 0x11u + i, "pin %u as found: %#x", 38 + i, model.cfg[38 + i]);
	}
}

static void
nothing_touched(const char *why)
{
	CHECK(!se_writes && !gcc_writes && !rpmh_calls && !model.writes && !mappings, "%s: nothing written, mapped or voted (%u %u %u %u %u)", why,
	    se_writes, gcc_writes, rpmh_calls, model.writes, mappings);
}

static void
rails_in_order(void)
{
	static const char *const order[] = { "set ldoa10 1800", "set ldoa9 640", "set ldoc1 1800", "set ldoc2 1304", "set ldoc10 3312", "rfclk rfclka2 0" };

	for (unsigned i = 0; i < 6; i++) {
		CHECK(rail_index(order[i]) == (int)i, "rail %u is '%s': at %d", i, order[i], rail_index(order[i]));
	}
}

/* the power pulses as Linux sends them (qca_regulator_init, then qca_power_off), in the order the chip's pin saw them. The phone's engine samples 32 times a
 * bit (measured, logs/011500-run.log): the driver's first way, sampling 32, gives the true 2400 (divider 96) and 115200 (divider 2). On a true 16x engine (os16)
 * that first way is 4800 and 230400, which the chip ignores, and the second way, sampling 16 (dividers 192 and 4), is the one that wakes it. */
static void
pulse_checks(const char *scenario)
{
	unsigned at = os16 ? 2 : 0;             /* the pulses of the way that worked: after the two of the way that did not */
	unsigned again = baud_lost ? 2 : 0;     /* baud_cycle's OFF and ON, after a baud the chip lost: then the power-down OFF comes after them */
	unsigned sampling = os16 ? 16 : 32, d2400 = os16 ? 192 : 96, d115200 = os16 ? 4 : 2;
	char text[200];

	CHECK(pulses == 3 + at + again && pulse_n == 3 + at + again && last_pulse == 0xc0, "pulse bytes (OFF, ON, and OFF at power-down; two more for a way that failed, two more after a lost baud), the last 0xc0: %u, last %#x", pulses, last_pulse);
	if (os16) {
		CHECK(pulse_log[0].byte == 0xc0 && pulse_log[0].baud == 4800 && pulse_log[1].byte == 0xfc && pulse_log[1].baud == 230400,
		    "the first way on a 16x engine: 4800 and 230400 baud (the chip does not hear): %u %u", pulse_log[0].baud, pulse_log[1].baud);
	}
	CHECK(pulse_log[at].byte == 0xc0 && pulse_log[at].baud == 2400 && pulse_log[at].cts_ignored, "OFF 0xc0 at 2400 baud, flow control off: %#x at %u (%d)",
	    pulse_log[at].byte, pulse_log[at].baud, pulse_log[at].cts_ignored);
	CHECK(pulse_log[at + 1].byte == 0xfc && pulse_log[at + 1].baud == 115200 && pulse_log[at + 1].cts_ignored, "ON 0xfc at 115200 baud, flow control off: %#x at %u (%d)",
	    pulse_log[at + 1].byte, pulse_log[at + 1].baud, pulse_log[at + 1].cts_ignored);
	CHECK(pulse_log[at + 2 + again].byte == 0xc0 && pulse_log[at + 2 + again].baud == 2400 && pulse_log[at + 2 + again].cts_ignored, "OFF again at power-down, at 2400 baud, with the sampling that worked");
	CHECK(pulse_log[at].rts_held && pulse_log[at + 1].rts_held && pulse_log[at + 2 + again].rts_held, "RTS held not ready (manual RFR) for each pulse, as hci_uart_set_flow_control(hu, true): %d %d %d",
	    pulse_log[at].rts_held, pulse_log[at + 1].rts_held, pulse_log[at + 2 + again].rts_held);
	CHECK(first_reset_rfr == 0, "RFR back to the hardware for the first command: %#x", first_reset_rfr);
	snprintf(text, sizeof(text), "pulse 1/5: UART to 2400 baud (divider %u of 7372800 Hz at sampling %u), flow control off", d2400, sampling);
	CHECK(logged(text), "the 2400 baud step said: %s", log_text);
	snprintf(text, sizeof(text), "UART 2400 8N1, no flow control, sampling %u divider %u (2400 baud)", sampling, d2400);
	CHECK(logged(text), "the engine's 2400 baud setup said: %s", log_text);
	snprintf(text, sizeof(text), "UART 115200 8N1, no flow control, sampling %u divider %u (115200 baud)", sampling, d115200);
	CHECK(logged(text), "the engine's 115200 baud setup said: %s", log_text);
	CHECK(logged("power pulse OFF: byte 0xc0 at 2400 baud") &&
	    logged("power pulse ON: byte 0xfc at 115200 baud") && logged("pulse 3/5: boot wait 100 ms") && logged("pulse 4/5: port opened again") &&
	    logged("UART 115200 8N1, CTS/RTS") && logged("power pulse OFF (power down): byte 0xc0 at 2400 baud"), "each step said: %s", log_text);
	CHECK(logged("bytes back after the OFF pulse (5 ms): none") && logged("bytes back after the ON pulse (100 ms): 1: 00 "),
	    "the single 0x00 after the ON pulse logged: %s", log_text);
	CHECK(logged("CTS after the boot wait: 1 (before the pulses: 0)") && logged("CTS after the re-init: 1") && logged("the line moved (the chip drives it)"),
	    "the CTS line after the boot wait and after the re-init: %s", log_text);
	/* the port is set up again between the ON pulse and the first command, with CTS/RTS flow control */
	/* (baud_lost: the last ON is baud_cycle's, after the first HCI_Reset, so only the first ON is checked there) */
	CHECK(baud_lost || starts_at_first_reset >= starts_at_on + 1, "the engine was set up again between the ON pulse and HCI_Reset: %u then %u", starts_at_on, starts_at_first_reset);
	CHECK(first_reset_baud == d115200, "the first HCI_Reset that reached the chip at 115200 (divider %u): %u", d115200, first_reset_baud);
	if (!strcmp(scenario, "pulse_cts_high")) {
		CHECK(first_reset_cts_ignored == 1, "(the reset that came was the one with CTS ignored)");
		CHECK(logged("TX timed out") && logged("sending HCI_Reset (CTS ignored)") && reset_count == 1, "CTS high stops the flow-controlled try; the one with CTS ignored goes: %s", log_text);
	} else {
		CHECK(first_reset_cts_ignored == 0 && (os16 || !logged("(CTS ignored)")), "the first HCI_Reset after the re-init with flow control on, answered: %d", first_reset_cts_ignored);
	}
	if (os16) {
		/* the way at sampling 32 was deaf: its three first commands (HCI_Reset twice, the version) heard by a chip that is not awake */
		CHECK(heard_asleep == 3, "the first way's three commands went to a chip that never woke: %u", heard_asleep);
		CHECK(logged("sampling 32 divider 96 (2400 baud)") && logged("sampling 32 divider 2 (115200 baud)") && logged("sampling 16 divider 192 (2400 baud)"),
		    "both samplings tried, the engine's own 16x one second: %s", log_text);
	} else {
		CHECK(heard_asleep == 0, "nothing sent to the chip before its ON pulse: %u", heard_asleep);
		CHECK(!logged("sampling 16 divider"), "the first way answered: no second sampling tried: %s", log_text);
	}
	CHECK(reset_count >= 1 && (strncmp(scenario, "pulse", 5) != 0 || reset_count == 1), "HCI_Reset sent once at level 2: %u", reset_count);
}

/* the number after TEXT in the log, as %u (the first TEXT found at or after FROM); 0 when there is none */
static unsigned
log_number(const char *from, const char *text)
{
	const char *at = strstr(from ? from : log_text, text);
	unsigned v = 0;

	if (at != NULL && sscanf(at + strlen(text), "%u", &v) == 1) {
		return v;
	}
	return 0;
}

#define NEAR(value, want, percent) ((uint64_t)(value) * 100 >= (uint64_t)(want) * (100 - (percent)) && (uint64_t)(value) * 100 <= (uint64_t)(want) * (100 + (percent)))

/* bt_wcn_probe=1: the measured TX baud, HCI_Reset read off the line, the receiver at other rates. The driver's first way is sampling 32, the phone's true
 * oversampling: "probe" is that engine; "probe_os16" a true 16x one (the 115200 setting then runs at 230400, and the probe finds the 16 and tries it too);
 * "probe_chip_230400" a 32x engine and a chip that talks at 230400. */
static void
probe_scenario(const char *scenario)
{
	bool wrong = os16, at230400 = !strcmp(scenario, "probe_chip_230400");
	unsigned measured, at, assumed = 32, real = os16 ? 16 : 32;
	const char *from;
	char text[200];

	boot_args = "bt_wcn=2 bt_wcn_probe=1";
	tx_timing = true;
	chip_baud = at230400 ? 230400 : 115200;
	engine[0x908 / 4] = 1;                  /* RX line high, CTS low: asserted */
	run(60);
	put_back();
	CHECK(logged("bt_wcn_probe=1: after the power pulse"), "the probe said it is on: %s", log_text);
	CHECK(logged("probe at sampling 32: GENI_IOS 0x1 (RX line 1, CTS line 0: ") && logged("so asserted"), "the CTS and RX lines as the engine sees them: %s", log_text);
	CHECK(probe_parked_ok && probe_loopbacks >= 4, "the TX pin parked high for every loopback of the probe (%u loopbacks)", probe_loopbacks);
	/* the TX baud measured at the 115200 setting (sampling 32, divider 2): 115200 on a true 32x engine, 230400 on a 16x one */
	from = strstr(log_text, "probe TX at the 115200 baud setting (sampling 32, divider 2): 64 bytes in ");
	CHECK(from != NULL, "the TX measurement at 115200 said: %s", log_text);
	if (from != NULL) {
		measured = log_number(from, "us, measured ");
		CHECK(NEAR(measured, wrong ? 230400 : 115200, 3), "measured %u baud at the 115200 setting (expected %u)", measured, wrong ? 230400 : 115200);
		CHECK(strstr(from, "(expected 115200)") && strstr(from, "loopback 80 of 80 bytes, the same"), "loopback of the 80 bytes the same: %s", log_text);
		at = log_number(from, "difference ");
		CHECK(NEAR(at, wrong ? 230400 : 115200, 6), "the difference method gives %u baud as well", at);
	}
	from = strstr(log_text, "probe TX at the 2400 baud setting (sampling 32, divider 96): 64 bytes in ");
	CHECK(from != NULL, "the TX measurement at 2400 said");
	if (from != NULL) {
		measured = log_number(from, "us, measured ");
		CHECK(NEAR(measured, wrong ? 4800 : 2400, 3) && strstr(from, "(expected 2400)"), "measured %u baud at the 2400 setting", measured);
	}
	if (wrong) {
		CHECK(logged("probe: real oversampling 16 (assumed 32: 115200 setting measured 2"), "the engine's real oversampling found: %s", log_text);
		CHECK(logged("probe true 115200 s16: HCI_Reset sent") && logged("probe true 115200 s16: 7 bytes in 2 words in 300 ms: 04@"), "a try at the true 115200 answered: %s", log_text);
		CHECK(logged("probe 115200 setting s32: 1 bytes in 1 words in 300 ms: 80@"), "at the engine's 230400 the chip is misread: %s", log_text);
		CHECK(logged("probe RX 230400 (divider 2, 230400 baud): 1 bytes") && logged("probe RX 460800 (divider 1, 460800 baud): 1 bytes") &&
		    logged("probe RX 921600: not reachable within 2% (7372800 Hz source, sampling 16"), "the scan at the real oversampling: %s", log_text);
		/* (the model's version request is answered at any rate: the bring-up goes on after the probe's misread HCI_Reset, with the UART put back as it was) */
		CHECK(logged("unexpected H4 packet type 0x80") && logged("stage uart: ok"), "after the probe the first way's own HCI_Reset is misread the same: %s", log_text);
	} else {
		CHECK(logged("probe: real oversampling 32 (assumed 32: 115200 setting measured 1"), "the real oversampling is the assumed one: %s", log_text);
		CHECK(!logged("probe true 115200"), "no second try when the assumption held");
		/* a true 32x engine from the 7.3728 MHz source: 230400 is divider 1, everything faster is out of reach */
		CHECK(logged("probe RX 230400 (divider 1, 230400 baud): "), "the reachable rate tried: %s", log_text);
		CHECK(logged("probe RX 460800: not reachable within 2% (7372800 Hz source, sampling 32") && logged("probe RX 921600: not reachable") &&
		    logged("probe RX 1000000: not reachable") && logged("probe RX 2000000: not reachable") && logged("probe RX 3000000: not reachable"),
		    "the others said unreachable: %s", log_text);
	}
	(void)assumed;
	snprintf(text, sizeof(text), "probe 115200 setting s32: HCI_Reset sent; RX line idle 1, ");
	/* HCI_Reset read off the line at the 115200 setting: its edges, the picture, the narrowest pulse; the bytes and words */
	CHECK(logged(text), "the capture's summary: %s", log_text);
	CHECK(logged("probe 115200 setting s32: edges (ns after TX done, H/L the level after): L"), "the edges listed: %s", log_text);
	CHECK(logged("probe 115200 setting s32: the first 5 ms, one bit per 20 us (1 high, from the left): ffff"), "the picture of the first 5 ms: %s", log_text);
	from = strstr(log_text, "probe 115200 setting s32: narrowest low pulse ");
	CHECK(from != NULL, "the narrowest pulse said: %s", log_text);
	if (from != NULL) {
		unsigned width = log_number(from, "narrowest low pulse "), baud = log_number(from, " ns -> "), shared = log_number(from, "3 or more pulses share ");
		unsigned shared_baud = log_number(strstr(from, "3 or more pulses share "), " ns -> ");

		/* (a host's reads of the pin are scheduled by a host: one read can come late and cut a pulse short, so the narrowest pulse alone is only
		 * roughly the bit; the width several pulses share is the bit within 15 percent) */
		CHECK(NEAR(baud, at230400 ? 230400 : 115200, 50), "the narrowest low pulse (%u ns) implies %u baud", width, baud);
		CHECK(NEAR(shared_baud, at230400 ? 230400 : 115200, 15), "the width 3 or more pulses share (%u ns) implies %u baud", shared, shared_baud);
		CHECK(strstr(from, "narrowest pulse of either level"), "the either-level line said");
	}
	if (!wrong && !at230400) {
		CHECK(logged("probe 115200 setting s32: 7 bytes in 2 words in 300 ms: 04@") && logged("0e@") && logged("probe 115200 setting s32: FIFO words (time, status, word): "),
		    "the seven bytes of the answer with their times: %s", log_text);
		CHECK(logged("probe RX 230400 (divider 1, 230400 baud): 1 bytes in 1 words in 300 ms: 80@"), "at 230400 the chip is misread: %s", log_text);
		CHECK(logged("stage uart: ok"), "the bring-up after the probe answered: %s", log_text);
	}
	if (at230400) {
		CHECK(logged("probe 115200 setting s32: 1 bytes in 1 words in 300 ms: 80@"), "at 115200 the chip (at 230400) is misread: %s", log_text);
		CHECK(logged("probe RX 230400 (divider 1, 230400 baud): 7 bytes in 2 words in 300 ms: 04@"), "the receiver at 230400 reads it: %s", log_text);
	}
	(void)real;
	CHECK(logged("probe done; the UART back at 115200 (sampling 32, CTS/RTS)"), "the UART put back after the probe: %s", log_text);
}

/* ---- level 4: what is handed over, and packets through it ------------------------------------------------------------------------ */

static const uint8_t read_bd_addr[] = { 1, 0x09, 0x10, 0 };
static const uint8_t read_local_version[] = { 1, 0x01, 0x10, 0 };

/* the controller's next packet by the bridge's receive, waiting WAIT_MS: its length (0: none; -1: out of step) */
static int
bridge_get(uint8_t *packet, unsigned wait_ms)
{
	return given.receive(packet, BT_H4_MOST, wait_ms);
}

struct hammer { unsigned sent, got, bad; };

static void *
hammer_thread(void *argument)
{
	struct hammer *h = argument;
	static const uint8_t reply_head[] = { 4, 0x0e, 10, 1, 0x09, 0x10, 0 };
	uint8_t packet[BT_H4_MOST];

	for (unsigned i = 0; i < 25; i++) {
		int n;

		if (given.send(read_bd_addr, sizeof(read_bd_addr)) == 0) {
			h->sent++;
		}
		while ((n = given.receive(packet, sizeof(packet), 2)) > 0) {
			h->got++;
			if (n != 13 || memcmp(packet, reply_head, sizeof(reply_head)) != 0 || memcmp(packet + 7, wire_address, 6) != 0) {
				h->bad++;
			}
		}
	}
	return NULL;
}

static void
handover_checks(const char *scenario)
{
	static uint8_t packet[BT_H4_MOST];
	static const uint8_t vendor_commands[][4] = { { 1, 0x48, 0xfc, 0 }, { 1, 0x00, 0xfc, 0 }, { 1, 0x14, 0xfc, 0 }, { 1, 0x17, 0xfc, 0 }, { 1, 0x01, 0xfc, 0 },
	    { 1, 0x1b, 0xfd, 0 }, { 1, 0xd7, 0xfd, 0 }, { 1, 0xe2, 0xfc, 0 } };
	uint8_t reply[300];
	int n;
	const bool refused = !strcmp(scenario, "handover_refused"), own = !strcmp(scenario, "handover_own_address");

	if (refused) {
		CHECK(bridge_starts == 1 && logged("handed to Darwin: NOT: board_bt_start says 12") && logged("stopped at: the controller was not handed to Darwin") &&
		    !logged("stage handover"), "a bridge that refuses: the run stops there: %s", log_text);
		put_back();
		CHECK(rail_was("off ldoc10 0") && rail_was("off ldoa9 0") && logged("dropping GCC votes") && pulse_log[pulse_n - 1].byte == 0xc0,
		    "and the chip is powered down as at any other stop: %s", log_text);
		return;
	}
	CHECK(logged("stage address: ok") && logged("stage handover: ok") && logged("handed to Darwin: the controller stays powered"), "the stages: %s", log_text);
	CHECK(logged("the controller is Darwin's from here on") && !logged("stopped at:") && !logged("bring-up stopped"), "said: %s", log_text);
	CHECK(bridge_starts == (!strcmp(scenario, "handover_retry") ? 3u : 1u), "board_bt_start called %u times", bridge_starts);
	if (!strcmp(scenario, "handover_retry")) {
		CHECK(logged("bt-wcn: done"), "the EAGAINs waited out: %s", log_text);
	}
	/* kept powered: nothing off, no OFF pulse after the last ON, the votes and the pins as the run left them */
	CHECK(!rail_was("off ldoc10 0") && !rail_was("off ldoa9 0") && !rail_was("off ldoc1 0") && !rail_was("off ldoc2 0"), "no rail of the chip's is off: %s", log_text);
	CHECK(pulse_n >= 2 && pulse_log[pulse_n - 1].byte == 0xfc && !logged("OFF (power down)") && !logged("dropping GCC votes") && voted(),
	    "no power-down pulse, the clocks still voted: %u pulses, last %#x", pulse_n, pulse_log[pulse_n - 1].byte);
	/* the address the service is to publish is the one the chip has, which is the one it was given (the loader's) unless it was given none */
	{
		static const uint8_t loader[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee }, factory[6] = { 0x00, 0x07, 0x64, 0x21, 0x90, 0x39 };
		uint8_t chip[6];

		btw_wire_address(chip, wire_address);
		CHECK(given.address == handed_address && memcmp(given_address, chip, 6) == 0, "the published address is the chip's: %02x:%02x:%02x:%02x:%02x:%02x",
		    given_address[0], given_address[1], given_address[2], given_address[3], given_address[4], given_address[5]);
		CHECK(memcmp(given_address, own ? factory : loader, 6) == 0, "and, as it was given %s, %s", own ? "none" : "the loader's", own ? "its own" : "the loader's");
		CHECK(own ? logged("the controller's address") && !writes_addr : writes_addr == 1 && !logged("is another"), "the address said and written: %s", log_text);
	}
	CHECK(given.send != NULL && given.receive != NULL && (given.required_quirks & BT_Q_VENDOR) && (given.required_quirks & BT_Q_VENDOR_EVENTS),
	    "a controller with the quirks that keep vendor commands from the chip");
	if (!strcmp(scenario, "handover_scan")) {
		CHECK(scans_on == 1 && inquiries == 1 && logged("scan done"), "the scan asked for ran before the handover: %u %u", scans_on, inquiries);
	} else {
		CHECK(scans_on == 0 && inquiries == 0 && event_masks == 0 && !logged("scan for"), "level 4 does not scan unless asked: %u %u", scans_on, inquiries);
	}

	/* what bluetoothd's vendor commands get in the kernel, whatever bt_quirks= says: an answer here, nothing for the chip */
	for (unsigned i = 0; i < sizeof(vendor_commands) / sizeof(vendor_commands[0]); i++) {
		CHECK(bt_answer_here(vendor_commands[i], 4, 0 | given.required_quirks, reply, sizeof(reply)) >= 7, "vendor command %02x%02x answered in the kernel", vendor_commands[i][2],
		    vendor_commands[i][1]);
	}

	if (!strcmp(scenario, "handover_threads")) {
		struct hammer a = { 0, 0, 0 }, c = { 0, 0, 0 };
		pthread_t ta, tc;
		unsigned before = reset_count;

		pthread_create(&ta, NULL, hammer_thread, &a);
		pthread_create(&tc, NULL, hammer_thread, &c);
		pthread_join(ta, NULL);
		pthread_join(tc, NULL);
		while ((n = given.receive(packet, sizeof(packet), 2)) > 0) {      /* what was left in the FIFO */
			a.got++;
			a.bad += n != 13;
		}
		CHECK(a.sent == 25 && c.sent == 25 && a.got + c.got == 50 && a.bad == 0 && c.bad == 0, "two threads' 50 packets: every one went whole, every reply came whole: "
		    "sent %u+%u, got %u+%u, bad %u+%u", a.sent, c.sent, a.got, c.got, a.bad, c.bad);
		(void)before;
		goto quiesce;
	}

	/* a command out, its answer in */
	CHECK(given.send(read_local_version, sizeof(read_local_version)) == 0 && tx_size == 4 && !memcmp(tx, read_local_version, 4), "the command reached the chip as it is");
	n = bridge_get(packet, 200);
	CHECK(n == 7 + 8 && packet[0] == 4 && packet[1] == 0x0e && packet[4] == 0x01 && packet[5] == 0x10 && packet[6] == 0, "its Command Complete whole: %d bytes", n);
	/* an ACL packet out: whole, byte for byte, 300 bytes of data (the model's buffer is 400) */
	{
		static uint8_t acl[5 + 300];

		acl[0] = 2;
		acl[1] = 0x01;
		acl[2] = 0x20;
		acl[3] = 300 & 0xff;
		acl[4] = 300 >> 8;
		for (unsigned i = 5; i < sizeof(acl); i++) {
			acl[i] = (uint8_t)(i * 13);
		}
		tx_size = 0;
		CHECK(given.send(acl, sizeof(acl)) == 0, "an ACL packet of 300 bytes sent");
		CHECK(engine[0x270 / 4] == sizeof(acl), "and put on the wire as one transfer");
	}
	/* a packet that is not whole, or none: refused, nothing sent */
	CHECK(given.send(read_local_version, 3) == EINVAL && given.send(read_local_version, 5) == EINVAL && given.send(NULL, 4) == EINVAL, "a length that is not the packet's is refused");
	{
		static const uint8_t event[] = { 4, 0x0e, 4, 1, 0, 0, 0 };

		CHECK(given.send(event, sizeof(event)) == EINVAL, "an event is not a packet a host sends");
	}
	/* the controller's debug log in front of an answer: skipped whole, the answer comes through the same call */
	logs_on = true;
	CHECK(given.send(read_bd_addr, sizeof(read_bd_addr)) == 0, "a command with the debug log on");
	{
		unsigned before = debug_packets;

		n = bridge_get(packet, 500);
		CHECK(n == 13 && packet[0] == 4 && packet[1] == 0x0e && !memcmp(packet + 7, wire_address, 6) && debug_packets == before + 1, "the log packet skipped, the answer whole: %d bytes, %u skipped", n,
		    debug_packets - before);
		CHECK(bridge_get(packet, 20) == 0, "nothing left over");
	}
	logs_on = false;
	/* what a chip may send that is not an answer: a lone sleep byte, an ACL packet from a device, a packet cut short, an event of 255 bytes */
	queue((const uint8_t[]){ 0xfd }, 1);
	queue((const uint8_t[]){ 4, 0x05, 4, 0x00, 0x34, 0x12, 0x13 }, 7);
	n = bridge_get(packet, 100);
	CHECK(n == 7 && packet[0] == 4 && packet[1] == 5, "a stray byte dropped, the event after it taken: %d", n);
	queue((const uint8_t[]){ 2, 0x34, 0x20, 3, 0, 0xaa, 0xbb, 0xcc }, 8);
	n = bridge_get(packet, 100);
	CHECK(n == 8 && packet[0] == 2 && packet[1] == 0x34 && packet[2] == 0x20 && packet[7] == 0xcc, "an ACL packet of a device's handle comes through (not the log's): %d", n);
	{
		static uint8_t big[3 + 255];

		big[0] = 4;
		big[1] = 0x3e;
		big[2] = 255;
		for (unsigned i = 3; i < sizeof(big); i++) {
			big[i] = (uint8_t)i;
		}
		queue(big, sizeof(big));
		n = bridge_get(packet, 100);
		CHECK(n == 258 && !memcmp(packet, big, 258), "the longest event whole: %d", n);
	}
	queue((const uint8_t[]){ 4, 0x3e, 10, 1 }, 4);
	{
		uint64_t t = now_us();

		n = bridge_get(packet, 100);
		CHECK(n == -1 && now_us() - t < 1500000, "a packet cut short: out of step, put back in step, in %u us (bounded)", (unsigned)(now_us() - t));
	}
	queue((const uint8_t[]){ 4, 0x05, 4, 0x00, 0x34, 0x12, 0x13 }, 7);
	n = bridge_get(packet, 100);
	CHECK(n == 7, "and the next packet is whole again: %d", n);
	{
		uint64_t t = now_us();

		n = bridge_get(packet, 30);
		CHECK(n == 0 && now_us() - t < 200000, "no packet: 0, in the time asked (%u us)", (unsigned)(now_us() - t));
	}
quiesce:
	/* the way back to the loader: both refused at once, the chip put down, as any other level's */
	hakios_bluetooth_quiesce();
	CHECK(given.send(read_bd_addr, sizeof(read_bd_addr)) == ENXIO && given.receive(packet, sizeof(packet), 5) == -1, "stopped: nothing sent, nothing received");
	put_back();
	CHECK(rail_was("off ldoc10 0") && rail_was("off ldoa9 0") && logged("dropping GCC votes"), "the quiesce put it all back: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const char *const names[] = { "off", "wrong_level", "other_board", "look", "look_clocks_off", "look_clocked_wrong_protocol", "clocks", "clocks_off_wait",
	    "clocks_dfs", "clocks_dfs_missing", "wrong_protocol", "power", "power_wifi", "power_mic", "power_busy", "power_rail_fails", "silent", "firmware",
	    "firmware_stock", "firmware_missing", "firmware_silent_after_nvm", "firmware_cc", "firmware_chatty", "firmware_addr_vendor", "firmware_real", "firmware_refused", "firmware_unanswered", "firmware_logs", "firmware_logs_stubborn", "baud_230400", "baud_3200000", "baud_unmoved", "baud_lost",
	    "baud_unreachable", "stock_follow", "stock_hunt", "hunt_230400", "no_address", "scan", "pulse", "pulse_default", "pulse_silent", "pulse_cts_high", "pulse_os16", "no_pulse", "probe", "probe_os16", "probe_chip_230400", "quiesce_midway", "quiesce_after",
	    "handover", "handover_scan", "handover_own_address", "handover_threads", "handover_refused", "handover_retry" };
	const char *scenario = argc > 1 ? argv[1] : NULL;
	bool pulsing;

	if (scenario == NULL) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			printf("%s\n", names[i]);
		}
		return 0;
	}
	os16 = !strcmp(scenario, "pulse_os16") || !strcmp(scenario, "probe_os16");
	model_os = os16 ? 16 : 32;
	real_files_on = !strcmp(scenario, "firmware_real");
	if (real_files_on && (getenv("BT_FW_DIR") == NULL || !read_real("crbtfw21.tlv", patch_file, sizeof(patch_file)) || !read_real("crnv21.bin", nvm_file, sizeof(nvm_file)))) {
		fprintf(stderr, "%-24s ok (BT_FW_DIR with the phone's crbtfw21.tlv and crnv21.bin not set: skipped)\n", scenario);
		return 0;
	}
	setup(!strcmp(scenario, "other_board") ? "phone-video" : "davinci");
	CHECK(b != NULL && (!strcmp(b->name, "davinci") || !strcmp(scenario, "other_board")), "the board");
	boot_args = "bt_wcn=2";
	wrong_protocol = !strcmp(scenario, "wrong_protocol") || !strcmp(scenario, "look_clocked_wrong_protocol");
	if (!strcmp(scenario, "off")) {
		boot_args = "bt_wcn=0";
		hakios_bluetooth_init();
		usleep(100000);
		nothing_touched("off");
		CHECK(!log_text[0], "off logs nothing: %s", log_text);
	} else if (!strcmp(scenario, "wrong_level")) {
		boot_args = "bt_wcn=0";
		hakios_bluetooth_init();
		boot_args = "bt_wcn=5";
		hakios_bluetooth_init();
		boot_args = "bt_wcn=-2";
		hakios_bluetooth_init();
		usleep(100000);
		nothing_touched("wrong levels");
		CHECK(!log_text[0], "a level that is none logs nothing: %s", log_text);
	} else if (!strcmp(scenario, "other_board")) {
		hakios_bluetooth_init();
		usleep(100000);
		nothing_touched("another board");
		CHECK(!logged("bt-wcn: level"), "no thread: %s", log_text);
	} else if (!strcmp(scenario, "look") || !strcmp(scenario, "look_clocks_off") || !strcmp(scenario, "look_clocked_wrong_protocol")) {
		boot_args = "bt_wcn=-1";
		clocks_off_until_voted = !strcmp(scenario, "look_clocks_off");
		if (!strcmp(scenario, "look_clocked_wrong_protocol")) {
			gcc_regs[TVOTE_REG / 4] |= TVOTE_BITS;    /* (the engine happens to be clocked) */
		}
		dfs_table_set(2);
		run(5);
		CHECK(!se_writes && !gcc_writes && !rpmh_calls && !model.writes, "level -1 writes nothing and votes nothing (%u %u %u %u)", se_writes,
		    gcc_writes, rpmh_calls, model.writes);
		CHECK(logged("RCG cmd") && logged("DFS mode: yes") && logged("DFS level 2:") && logged("DFS level at 7372800 Hz: 2"), "the clock read and its DFS table said: %s", log_text);
		CHECK(logged("gpio38 cfg 0x11") && logged("gpio41 cfg 0x14"), "the pins' configuration said");
		CHECK(logged("GPLL0 vote 0x1 mode 0 L 31 frac 0x4000 user_ctl 0x102: main 600000000 Hz, even output 300000000 Hz (output enabled"), "GPLL0's state said: %s", log_text);
		CHECK(logged("stage look: ok") || wrong_protocol, "the look stage: %s", log_text);
		if (clocks_off_until_voted) {
			CHECK(logged("the serial engine's clocks are off") && !logged("GENI_FW_REVISION_RO") && !se_reads_off, "engine not read while off: %s", log_text);
		}
		if (wrong_protocol) {
			CHECK(logged("SE protocol is not UART") && logged("stopped at: the engine is clocked already"), "protocol said: %s", log_text);
		}
	} else if (!strcmp(scenario, "clocks") || !strcmp(scenario, "clocks_off_wait") || !strcmp(scenario, "clocks_dfs") ||
	    !strcmp(scenario, "clocks_dfs_missing") || !strcmp(scenario, "wrong_protocol")) {
		boot_args = "bt_wcn=1";
		clocks_off_until_voted = !strcmp(scenario, "clocks_off_wait");
		dfs = !strncmp(scenario, "clocks_dfs", 10);
		if (dfs) {
			dfs_table_set(!strcmp(scenario, "clocks_dfs") ? 3 : -1);
		}
		run(5);
		CHECK(!rpmh_calls && !tx_size && !loopbacks && reset_count == 0, "level 1 powers nothing and sends nothing");
		put_back();
		CHECK(!se_reads_off, "no engine register read while its clocks were off: %u", se_reads_off);
		if (wrong_protocol) {
			CHECK(logged("protocol 1") && logged("SE protocol is not UART") && logged("is not a free UART") && !logged("stage clocks: ok"),
			    "a non-UART engine: stopped: %s", log_text);
		} else if (!strcmp(scenario, "clocks_dfs_missing")) {
			CHECK(logged("no level of 7372800 Hz") && logged("stopped at: the engine's clocks") && !logged("stage clocks"), "DFS without the level: stopped: %s", log_text);
			CHECK(!rcg_writes, "no write to a DFS generator");
		} else if (dfs) {
			CHECK(logged("DFS level 3 (7372800 Hz)") && logged("stage clocks: ok") && !rcg_writes, "DFS: the level chosen, the generator not written: %s", log_text);
		} else {
			CHECK(logged("7372800 Hz") && logged("GENI_FW_REVISION_RO 0x200 (protocol 2)") && logged("stage clocks: ok") && logged("dropping GCC votes"),
			    "clocks, engine read, votes dropped: %s", log_text);
			CHECK(rcg_writes > 0 && !strstr(log_text, "stage power"), "generator programmed, nothing more");
		}
	} else if (!strncmp(scenario, "probe", 5)) {
		probe_scenario(scenario);
	} else {
		static const struct { const char *scenario, *args; } args[] = {
			{ "power", "bt_wcn=2" }, { "power_wifi", "bt_wcn=2 mpss=1" }, { "power_mic", "bt_wcn=2 mic_vreg=1" }, { "power_busy", "bt_wcn=2" }, { "power_rail_fails", "bt_wcn=2" }, { "silent", "bt_wcn=2 bt_wcn_pulse=0" },
			{ "firmware", "bt_wcn=3" }, { "firmware_stock", "bt_wcn=3 bt_wcn_nvm=1" }, { "firmware_missing", "bt_wcn=3" },
			{ "firmware_silent_after_nvm", "bt_wcn=3" }, { "firmware_cc", "bt_wcn=3" }, { "firmware_chatty", "bt_wcn=3" }, { "firmware_addr_vendor", "bt_wcn=3" },
			{ "firmware_refused", "bt_wcn=3" }, { "firmware_unanswered", "bt_wcn=3" },
			{ "firmware_logs", "bt_wcn=3" }, { "firmware_logs_stubborn", "bt_wcn=3" },
			{ "baud_230400", "bt_wcn=3 bt_wcn_baud=230400" }, { "baud_3200000", "bt_wcn=3 bt_wcn_baud=3200000" }, { "baud_unmoved", "bt_wcn=3 bt_wcn_baud=3200000" },
			{ "baud_lost", "bt_wcn=3 bt_wcn_baud=3200000 mpss=1" }, { "baud_unreachable", "bt_wcn=3 bt_wcn_baud=720000" },
			{ "stock_follow", "bt_wcn=3 bt_wcn_nvm=1 bt_wcn_baud=1" }, { "stock_hunt", "bt_wcn=3 bt_wcn_nvm=1" }, { "hunt_230400", "bt_wcn=3" },
			{ "firmware_real", "bt_wcn=3 bt_wcn_scan=8" }, { "no_address", "bt_wcn=3" }, { "scan", "bt_wcn=3 bt_wcn_scan=1" }, { "pulse", "bt_wcn=2 bt_wcn_pulse=1" }, { "pulse_default", "bt_wcn=2" },
			{ "pulse_silent", "bt_wcn=2" }, { "pulse_cts_high", "bt_wcn=2" }, { "pulse_os16", "bt_wcn=2" },
			{ "no_pulse", "bt_wcn=2 bt_wcn_pulse=0" },
			{ "quiesce_midway", "bt_wcn=2" }, { "quiesce_after", "bt_wcn=3" },
			{ "handover", "bt_wcn=4" }, { "handover_scan", "bt_wcn=4 bt_wcn_scan=1" }, { "handover_own_address", "bt_wcn=4" }, { "handover_threads", "bt_wcn=4" },
			{ "handover_refused", "bt_wcn=4" }, { "handover_retry", "bt_wcn=4" },
		};
		unsigned timeout = real_files_on ? 90 : 20;

		for (unsigned i = 0; i < sizeof(args) / sizeof(args[0]); i++) {
			if (!strcmp(scenario, args[i].scenario)) {
				boot_args = args[i].args;
			}
		}
		silent = !strcmp(scenario, "silent");
		pulsing = strcmp(scenario, "silent") != 0 && strcmp(scenario, "no_pulse") != 0;        /* the default from level 2 */
		deaf = !strcmp(scenario, "pulse_silent");
		needs_pulse = !strncmp(scenario, "pulse", 5);
		cts_blocks = !strcmp(scenario, "pulse_cts_high");
		rail_busy_once = !strcmp(scenario, "power_busy");
		fail_rail = !strcmp(scenario, "power_rail_fails") ? "ldoc2" : NULL;
		no_files = !strcmp(scenario, "firmware_missing");
		reset_after_nvm_silent = !strcmp(scenario, "firmware_silent_after_nvm");
		no_address = !strcmp(scenario, "no_address");
		seg_cc = !strcmp(scenario, "firmware_cc");
		chatty = !strcmp(scenario, "firmware_chatty");
		addr_vendor = !strcmp(scenario, "firmware_addr_vendor");
		seg_refuse = !strcmp(scenario, "firmware_refused");
		seg_silent = !strcmp(scenario, "firmware_unanswered");
		baud_moves = !strncmp(scenario, "handover", 8) || !strcmp(scenario, "baud_230400") || !strcmp(scenario, "baud_3200000") || !strcmp(scenario, "baud_lost") || !strcmp(scenario, "stock_follow");
		baud_lost = !strcmp(scenario, "baud_lost");
		moves_at_nvm = !strcmp(scenario, "stock_hunt") || !strcmp(scenario, "hunt_230400");
		hunt_rate = !strcmp(scenario, "hunt_230400") ? 230400 : 0;
		logs_after_nvm = !strncmp(scenario, "firmware_logs", 13);
		logs_stubborn = !strcmp(scenario, "firmware_logs_stubborn");
		if (seg_silent || reset_after_nvm_silent || moves_at_nvm) {
			timeout = 40;                   /* (the last segment's 10 s answer wait runs out) */
		}
		if (chatty) {
			patch_file[4 + 10] = 1;         /* download mode 1: no vendor event for the segments but the last (and this chip sends a Command Complete for each) */
		}
		no_address = no_address || !strcmp(scenario, "handover_own_address");
		bridge_mode = !strcmp(scenario, "handover_refused") ? 1 : !strcmp(scenario, "handover_retry") ? 2 : 0;
		if (!strncmp(scenario, "handover", 8)) {
			timeout = 40;
		}
		block_on_getver = !strcmp(scenario, "quiesce_midway");
		if (block_on_getver) {
			hakios_bluetooth_init();
			for (unsigned i = 0; i < 10000 && !blocked; i++) {
				usleep(1000);
			}
			CHECK(blocked, "the thread reached the version's request: %s", log_text);
			/* the way back to the loader, in the middle of the run: everything put back by it alone */
			hakios_bluetooth_quiesce();
			put_back();
			CHECK(!rail_was("off ldoa10 0") && rail_was("off ldoc10 0") && rail_was("off ldoa9 0"), "the rail_log off at quiesce (Wi-Fi is not running), the codec's io rail left on");
			CHECK(logged("dropping GCC votes"), "votes dropped");
			unsigned calls = rpmh_calls, writes = gcc_writes + model.writes;

			hakios_bluetooth_quiesce();
			CHECK(calls == rpmh_calls && writes == gcc_writes + model.writes, "a second quiesce does nothing");
			release_thread = true;
			for (unsigned i = 0; i < 10000 && !logged("bt-wcn: done"); i++) {
				usleep(1000);
			}
			CHECK(logged("bt-wcn: done"), "the thread ended: %s", log_text);
			CHECK(calls == rpmh_calls, "nothing voted after the quiesce: %u -> %u", calls, rpmh_calls);
			goto end;
		}
		run(timeout);
		if (!strncmp(scenario, "handover", 8)) {
			handover_checks(scenario);
			goto end;
		}
		CHECK(bridge_starts == 0, "levels up to 3 hand nothing to Darwin: %u", bridge_starts);
		put_back();
		CHECK(!se_reads_off, "engine registers read while off");
		if (strcmp(scenario, "power_rail_fails") != 0) {
			rails_in_order();
			CHECK(logged("stage look: ok") && logged("stage clocks: ok") && logged("stage power: ok"), "the first three stages: %s", log_text);
		}
		if (!strcmp(scenario, "power_rail_fails")) {
			CHECK(logged("supply ldoc2 1304 mV on: FAILED") && logged("stopped at: the regulators") && reset_count == 0, "a rail refused: stopped, no UART");
			CHECK(rail_was("off ldoc2 0") && rail_was("off ldoc1 0") && !rail_was("off ldoa10 0") && !rail_was("off ldoc10 0") &&
			    !rail_was("set ldoc10 3312"), "the rail_log voted (also the refused one) put back, the others never voted: log");
			CHECK(!model.writes, "no pin touched before the power");
			goto end;
		}
		CHECK(logged("stage uart: ok") || silent || deaf, "the UART stage: %s", log_text);
		if (deaf) {
			/* the pulse sequence at both samplings (OFF, ON, the re-init, three tries each), and the power-down's OFF; nothing ever heard */
			CHECK(logged("stopped at: no answer to HCI_Reset (the power pulse sequence at both samplings tried)") && reset_count == 0 && heard_asleep == 6,
			    "both samplings tried, three commands each: %u heard", heard_asleep);
			/* (the model's engine really samples 32 times, as the phone's does: the first way, sampling 32, gives the true 2400 and 115200; the second, sampling 16
			 * with divider 192, is 1200 baud to it, and its ON (divider 4) 57600, and the power-down's OFF, with the sampling last used, 1200) */
			CHECK(pulses == 5 && pulse_n == 5 && pulse_log[0].baud == 2400 && pulse_log[1].baud == 115200 && pulse_log[2].baud == 1200 &&
			    pulse_log[3].baud == 57600 && pulse_log[4].baud == 1200, "OFF, ON at the right rates at sampling 32, the second way's own, and the power-down OFF: %u pulses", pulses);
			CHECK(logged("sampling 16 divider 192 (2400 baud)") && logged("CTS after the boot wait: 0") && logged("the line never moved"),
			    "the second sampling's 2400 baud (192), the line never moved: %s", log_text);
			CHECK(loopbacks == 1 && logged("the engine's own loopback, once"), "the engine's own loopback once, at the end: %u", loopbacks);
			CHECK(logged("bring-up stopped; powering down") && rail_was("off ldoc10 0") && !rail_was("off ldoa10 0"), "powered down");
			goto end;
		}
		if (silent) {
			/* (the two ways at sampling 16 send at a true 57600 on this 32x engine: the chip cannot read them, counted as garbled, not as resets) */
			CHECK(logged("stopped at: no answer to HCI_Reset") && reset_count == 2 && garbled == 2 && loopbacks == 4, "four ways tried: %u resets, %u garbled, %u loopbacks",
			    reset_count, garbled, loopbacks);
			garbled = 0;
			CHECK(logged("bring-up stopped; powering down") && rail_was("off ldoc10 0") && !rail_was("off ldoa10 0"), "powered down");
			goto end;
		}
		CHECK(logged("product id 0xa, patch version 0x1, ROM version 0x201, SoC id 0x40020140") &&
		    logged("firmware files by this ROM version: /fw/crbtfw21.tlv and /fw/crnv21.bin"), "version and the names chosen by it: %s", log_text);
		if (!pulsing) {
			CHECK(logged("loopback: 5 of 5 bytes back, the same") && loopbacks == 1, "the engine's own loopback worked");
		} else {
			CHECK(loopbacks == 0 && !logged("loopback:"), "the pulse sequence runs no loopback (its probe bytes would go out on the TX line): %u", loopbacks);
		}
		/* the io rail (L10A) is the WCD937x codec's supply too (Android's tree): never switched off, mic_vreg or not */
		CHECK(!rail_was("off ldoa10 0") && logged("supply ldoa10 left on (the codec's (WCD937x) too)"), "the io rail the codec shares is left on");
		if (!strcmp(scenario, "power_mic")) {
			CHECK(rail_was("off ldoc10 0"), "with mic_vreg=1 the other rails still go off");
		}
		if (!strcmp(scenario, "power_wifi")) {
			CHECK(!rail_was("off ldoc1 0") && !rail_was("off ldoc2 0") && !rail_was("off ldoc10 0") && !rail_was("off ldoa9 0") && logged("supply ldoc10 left on (Wi-Fi's too)"),
			    "Wi-Fi's rail_log left on");
		} else if (strcmp(scenario, "power_mic") != 0 && strcmp(scenario, "baud_lost") != 0) {     /* (baud_lost runs with mpss=1: the rails stay on) */
			CHECK(rail_index("off ldoc10 0") < rail_index("off ldoc2 0") && rail_index("off ldoc2 0") < rail_index("off ldoc1 0") &&
			    rail_index("off ldoc1 0") < rail_index("off ldoa9 0") && rail_index("off ldoc10 0") > rail_index("rfclk rfclka2 0"),
			    "the rail_log off in the reverse order");
		}
		if (!strcmp(scenario, "power_busy")) {
			CHECK(busy_given >= 1 && logged("supply ldoa10 1800 mV on: ok"), "a helper that said busy once is asked again");
		}
		if (!pulsing) {
			CHECK(pulses == 0 && !logged("power pulse OFF"), "no pulse byte with bt_wcn_pulse=0: %u", pulses);
		} else {
			pulse_checks(scenario);
		}
		if (!strncmp(scenario, "power", 5) || !strncmp(scenario, "pulse", 5)) {
			CHECK(!segments_seen && !logged("stage firmware"), "level 2 sends no firmware");
		}
		if (!strncmp(scenario, "baud_", 5) || !strncmp(scenario, "stock_", 6) || !strcmp(scenario, "hunt_230400")) {
			/* the nvm's tag 17 as the made file has it (data at 38, the baud code its third byte); the clock generator as the run found it at the end */
			unsigned t17 = 38;
			bool restored = gcc_regs[TRCG / 4 + 1] == 0x105 && gcc_regs[TRCG / 4 + 2] == 7 && gcc_regs[TRCG / 4 + 3] == 8 && gcc_regs[TRCG / 4 + 4] == 9;

			CHECK(restored, "the clock generator's registers put back at the end: %#x %#x %#x %#x", gcc_regs[TRCG / 4 + 1], gcc_regs[TRCG / 4 + 2], gcc_regs[TRCG / 4 + 3],
			    gcc_regs[TRCG / 4 + 4]);
			CHECK(pulse_log[pulse_n - 1].byte == 0xc0 && pulse_log[pulse_n - 1].baud == 2400, "the power-down OFF pulse at a true 2400 baud whatever the clock was: %u", pulse_log[pulse_n - 1].baud);
			if (!strcmp(scenario, "baud_230400")) {
				CHECK(baud_cmds == 1 && last_baud_code == 5 && chip_rate == 230400, "0xfc48 with the code of 230400: %u commands, code %#x", baud_cmds, last_baud_code);
				CHECK(logged("baud 115200 -> 230400: vendor command 0xfc48, code 0x5") && logged("the controller answers at 230400 baud") &&
				    logged("UART 230400 8N1, CTS/RTS, sampling 32 divider 1 (230400 baud)"), "the step said: %s", log_text);
				CHECK(nvm_got[t17 + 2] == 5 && nvm_got[t17] == 0x02 && logged("tag 17 82 01 11 -> 02 01 05") && logged("the file asks for 3200000 baud, what is sent asks for 230400"),
				    "the configuration asks for 230400 too: %02x %02x %02x", nvm_got[t17], nvm_got[t17 + 1], nvm_got[t17 + 2]);
				CHECK(logged("stage firmware: ok") && logged("stage address: ok") && writes_addr == 1 && !logged("the engine's clock moved"), "all the stages at 230400 on the 7.3728 MHz clock: %s", log_text);
			} else if (!strcmp(scenario, "baud_3200000") || !strcmp(scenario, "stock_follow")) {
				CHECK(baud_cmds == 1 && last_baud_code == 0x11 && chip_rate == 3200000, "0xfc48 with the code of 3.2 Mbaud: %u commands, code %#x", baud_cmds, last_baud_code);
				CHECK(logged("baud 115200 -> 3200000: vendor command 0xfc48, code 0x11, then the UART to 3200000 baud on a 102400000 Hz source") &&
				    logged("the engine's clock moved: parent 6, m 128 n 375 = 102400000 Hz (cfg 0x2601)") && logged("UART 3200000 8N1, CTS/RTS, sampling 32 divider 1 (3200000 baud)") &&
				    logged("the controller answers at 3200000 baud"), "the step said: %s", log_text);
				CHECK(logged("stage firmware: ok") && logged("stage address: ok") && writes_addr == 1, "all the stages at 3.2 Mbaud: %s", log_text);
				if (!strcmp(scenario, "stock_follow")) {
					CHECK(!memcmp(nvm_got, nvm_file, nvm_size) && logged("sending /fw/crnv21.bin as the file is") && logged("the stock file's baud"), "the stock file sent as it is, its own baud followed");
				} else {
					CHECK(nvm_got[t17 + 2] == 0x11 && nvm_got[t17] == 0x02 && logged("tag 17 82 01 11 -> 02 01 11"), "the configuration asks for 3.2 Mbaud, the flag off");
				}
			} else if (!strcmp(scenario, "baud_unmoved")) {
				CHECK(baud_cmds == 1 && chip_rate == 115200 && garbled == 1, "the chip ignored 0xfc48: the reset at 3.2 Mbaud was noise to it: %u garbled", garbled);
				garbled = 0;
				CHECK(logged("no answer at 3200000 baud: the UART back to 115200") && logged("the controller did not move: it answers at 115200 baud") && logged("stage firmware: ok") &&
				    logged("stage address: ok") && nvm_got[t17 + 2] == 0, "back at 115200 and asked there; the configuration asks for 115200: %s", log_text);
			} else if (!strcmp(scenario, "baud_lost")) {
				/* the chip went to 4800 (nobody hears it): asked at 3.2 Mbaud and 115200 in vain, then off and on again (kiwiiiii-eth's fallback), at 115200 */
				CHECK(baud_cmds == 1 && chip_rate == 115200 && garbled == 2 && segments_seen > 0, "the chip powered off and on, then the firmware sent at 115200: %u commands, %u garbled", baud_cmds, garbled);
				garbled = 0;
				CHECK(logged("the controller off and on again, to be at 115200 baud") && logged("stage firmware: ok") && logged("stage address: ok") &&
				    nvm_got[t17 + 2] == 0, "powered again at 115200; the configuration asks for 115200: %s", log_text);
			} else if (!strcmp(scenario, "baud_unreachable")) {
				CHECK(baud_cmds == 0 && chip_rate == 115200 && logged("bt_wcn_baud=720000: no code for it or not reachable here: the controller stays at 115200 baud") && logged("stage address: ok") &&
				    nvm_got[t17 + 2] == 0, "720000 baud has no entry: the run stays at 115200: %s", log_text);
			} else if (!strcmp(scenario, "stock_hunt")) {
				CHECK(!memcmp(nvm_got, nvm_file, nvm_size) && chip_rate == 3200000 && nvm_baud_after == 0x11, "the stock file sent as it is: the chip went to 3.2 Mbaud at the reset");
				CHECK(logged("no answer at 115200 baud after the configuration: the stock file asks for another baud") && logged("listening at 3200000 baud") &&
				    logged("the engine's clock moved: parent 6, m 128 n 375") && logged("HCI_Reset answered at 3200000 baud (not at 115200): the host goes on at that baud") &&
				    logged("stage firmware: ok") && logged("stage address: ok") && writes_addr == 1, "found at the file's baud, the rest done there: %s", log_text);
				CHECK(!logged("listening at 230400 baud"), "stopped hunting when it answered");
			} else if (!strcmp(scenario, "hunt_230400")) {
				CHECK(chip_rate == 230400 && garbled == 1, "the chip is at 230400 after the reset though the file said 115200: the try at 3.2 Mbaud was noise to it: %u", garbled);
				garbled = 0;
				CHECK(logged("listening at 3200000 baud") && logged("listening at 230400 baud") && logged("HCI_Reset answered at 230400 baud (not at 115200): the host goes on at that baud") &&
				    logged("stage firmware: ok") && logged("stage address: ok") && writes_addr == 1, "listened at the file's baud and at 230400: %s", log_text);
			}
			goto end;
		}
		if (!strncmp(scenario, "firmware_logs", 13)) {
			CHECK(logs_after_nvm && logging_offs == 1 && debug_packets == log_packets_sent && debug_packets >= 2 && debug_bytes == debug_packets * 498u,
			    "every log packet read whole and counted: %u of %u sent, %u bytes, %u logging-off commands", debug_packets, log_packets_sent, debug_bytes, logging_offs);
			CHECK(logged("SoC debug log: an ACL packet of handle 0x2edc, 493 bytes (493 read)") && logged("its first bytes: e9 01 00 00 0a ff 20 04 01 00 9b 07 00 80 14 00"),
			    "the first log packet said: %s", log_text);
			CHECK(!logged("unexpected H4 packet type") && !logged("unexpected H4 ACL"), "no byte of the log taken for something else: %s", log_text);
			CHECK(logged("stage firmware: ok") && logged("stage address: ok") && writes_addr == 1 && resets_after_write == 1 && reads >= 1 && logged("is the one given"),
			    "the address written and read back through the log: %s", log_text);
			if (logs_stubborn) {
				CHECK(logs_on && logged("SoC debug logging command: no answer in 1500 ms") && debug_packets >= 8, "a controller that keeps logging: the run still completes: %u packets", debug_packets);
			} else {
				CHECK(!logs_on && logged("SoC debug logging command: taken") && debug_packets <= 4, "logging off stops the packets: %u seen", debug_packets);
			}
			CHECK(logged("the controller's SoC debug log: "), "the summary says how much log was skipped");
		}

		if (!strncmp(scenario, "firmware", 8) || !strcmp(scenario, "no_address") || !strcmp(scenario, "scan") || !strcmp(scenario, "quiesce_after")) {
			if (!strcmp(scenario, "firmware_missing")) {
				CHECK(logged("no /fw/crbtfw21.tlv in the RAM disks") && logged("stopped at: the patch was not taken") && !segments_seen,
				    "no files: stopped, nothing sent: %s", log_text);
				goto end;
			}
			if (seg_refuse || seg_silent) {
				/* the patch's last segment refused or never answered: stopped there, nothing more sent, the chip powered down (its OFF pulse, at the
				 * sampling that worked), every rail of its own off; bounded: the answer is waited for 10 s, no more */
				CHECK(patch_have == patch_size && nvm_have == 0 && segments_seen == bt_qca_segments(patch_size), "the patch sent, no configuration: %u %u", patch_have, nvm_have);
				char fate[96];

				snprintf(fate, sizeof(fate), seg_refuse ? "segment %u refused (status 0x1): 04 ff 03 00 04 01" : "segment %u: no answer within 10000 ms",
				    bt_qca_segments(patch_size) - 1);
				CHECK(logged(fate), "the last segment's fate said (%s): %s", fate, log_text);
				CHECK(logged("stopped at: the patch was not taken") && logged("bring-up stopped; powering down") && !logged("stage firmware") &&
				    reset_count == 1, "stopped, no HCI_Reset after: %s", log_text);
				CHECK(pulse_n >= 3 && pulse_log[pulse_n - 1].byte == 0xc0 && pulse_log[pulse_n - 1].baud == 2400 && rail_was("off ldoc10 0") &&
				    rail_was("off ldoa9 0") && logged("dropping GCC votes"), "the chip powered down: its OFF pulse at a true 2400, its rails off");
				goto end;
			}
			{
				/* the offsets of the tags' data: the made file's, or the phone's own crnv21.bin's (tag 2 at 20, tag 17 at 55, tag 27 at 145) */
				unsigned t17 = real_files_on ? 55 : 38, t27 = real_files_on ? 145 : 59, patch_segments = bt_qca_segments(patch_size), nvm_segments = bt_qca_segments(nvm_size);
				char text[300];
				unsigned patch_mode = patch_file[4 + 10], strays = chatty ? (patch_segments - 1) * 8 : 0;

				CHECK(patch_have == patch_size && !memcmp(patch_got, patch_file, patch_size), "the patch arrived whole: %u of %u", patch_have, patch_size);
				snprintf(text, sizeof(text), "a TLV patch, %u bytes in %u segments (download mode %u, product 0xa, ROM build 0x201, patch 0x2)", patch_size, patch_segments, patch_mode);
				CHECK(logged(text), "the patch's header said: %s", log_text);
				CHECK(logged("patch header: type 1, length ") && (real_files_on ? logged("format 1, signature 2, entry 0x209e4; 256 bytes after the total size (the signature)") && !logged("the sizes do not agree") : true),
				    "Linux's header fields said (the real file's sizes agree): %s", log_text);
				snprintf(text, sizeof(text), "crbtfw21.tlv taken (%u segments of at most 243 bytes, %u of them without an answer asked, %u unrequested bytes back, ", patch_segments,
				    patch_mode == 0 || patch_mode == 2 ? 0 : patch_segments - 1, strays);
				CHECK(logged(text), "the patch's download said (only the last segment answered when the mode says so): %s", log_text);
				CHECK(segments_seen == patch_segments + nvm_segments && seg_acks == (patch_mode == 0 || patch_mode == 2 ? patch_segments : 1) + nvm_segments,
				    "every segment of both files sent once (%u), answered as asked (%u)", segments_seen, seg_acks);
				CHECK(nvm_have == nvm_size, "the configuration arrived whole: %u of %u", nvm_have, nvm_size);
				snprintf(text, sizeof(text), "tag 17 at %u, tag 27 at %u, tag 2 at 20", t17, t27);
				CHECK(logged(text), "the tags found: %s", log_text);
				CHECK(logged("section 0: type 2") && logged("section 1: type 3") && logged("(the records tags 2, 17 and 27 are read from)"), "the file's sections said: %s", log_text);
				if (!strcmp(scenario, "firmware_stock")) {
					CHECK(!memcmp(nvm_got, nvm_file, nvm_size) && logged("sending /fw/crnv21.bin as the file is"), "stock: sent as it is");
				} else {
					CHECK(nvm_have == nvm_size && nvm_got[t17] == 0x02 && nvm_got[t17 + 1] == 0x01 && nvm_got[t17 + 2] == 0 && nvm_got[t17 + 3] == 0x08,
					    "tag 17 changed in what was sent: %02x %02x %02x", nvm_got[t17], nvm_got[t17 + 1], nvm_got[t17 + 2]);
					for (uint32_t i = 0; i < nvm_size; i++) {
						bool ours = i == t17 || i == t17 + 2 || i == t27;

						CHECK(ours || nvm_got[i] == nvm_file[i], "byte %u of the configuration changed that is not one of the three", i);
					}
					CHECK(nvm_got[t27] == 0 && nvm_file[t27] == 1 && nvm_file[t17 + 2] == 0x11 && nvm_file[t17] == 0x82, "tag 27 off in what was sent, the original in the RAM disk untouched");
					CHECK(logged("tag 17 82 01 11 -> 02 01 00") && logged("tag 27 (in-band sleep) 01 -> 00"), "the change said: %s", log_text);
				}
			}
			if (!strcmp(scenario, "firmware_silent_after_nvm")) {
				CHECK(resets_after_nvm == 1 && logged("no answer at 115200 baud after the configuration") && logged("stopped at: no answer to HCI_Reset after the firmware") &&
				    !logged("stage firmware"), "the controller silent after its configuration: said and stopped: %s", log_text);
				CHECK(rail_was("off ldoc10 0") && !rail_was("off ldoa10 0"), "powered down (the codec's io rail left on)");
				/* the host listened and asked again at the file's 3.2 Mbaud and at 230400: noise to a chip at 115200 */
				CHECK(garbled == 2 && logged("listening at 3200000 baud") && logged("listening at 230400 baud") && !logged("HCI_Reset answered at"), "the hunt: %u garbled: %s", garbled, log_text);
				garbled = 0;
				goto end;
			}
			CHECK(resets_after_nvm == 1 && logged("stage firmware: ok") && logged("stage address: ok"), "reset after the firmware, address stage: %s", log_text);
			CHECK(version_asks == 2 && logged("after the firmware: patch version 0x2 (the controller said 0x1 before, the patch file has 0x2): the patch is in"),
			    "the version asked before and after the firmware, the patch's version found: %u asks: %s", version_asks, log_text);
			if (chatty) {
				CHECK(logged("unexpected H4 packet type 0xfd") && logged("stage firmware: ok"), "a stray byte before HCI_Reset's answer passed over: %s", log_text);
				CHECK(strays_sent == bt_qca_segments(patch_size) - 1, "a chatty chip's Command Completes (each seen by the driver and thrown away, counted above): %u sent", strays_sent);
			}
			if (!strcmp(scenario, "no_address")) {
				CHECK(!writes_addr && logged("no usable address in /chosen") && logged("stage address: ok"), "no address: not written");
			} else {
				CHECK(resets_after_write == 1 && logged("address after an HCI_Reset: 02:aa:bb:cc:dd:ee") && logged("the address stays through an HCI_Reset"),
				    "the address read again after an HCI_Reset: %u resets: %s", resets_after_write, log_text);
				CHECK(!addr_vendor || logged("H4 event +0: 04 ff 02 14 00"), "the vendor event that answered the write was seen");
				CHECK(writes_addr == 1 && !memcmp(written_address, "\x02\xaa\xbb\xcc\xdd\xee", 6) && !memcmp(wire_address, "\xee\xdd\xcc\xbb\xaa\x02", 6),
				    "the loader's address written high byte first (as Linux's qca_set_bdaddr), kept low byte first");
				CHECK(logged("address the controller has: 00:07:64:21:90:39") && logged("address to give it: 02:aa:bb:cc:dd:ee") &&
				    logged("address read back: 02:aa:bb:cc:dd:ee") && logged("is the one given"), "the address said before, after: %s", log_text);
			}
		}
		if (!strcmp(scenario, "scan") || real_files_on) {
			CHECK(scans_on == 1 && inquiries == 1 && event_masks == 1, "scan on, inquiry, mask once: %u %u %u", scans_on, inquiries, event_masks);
			CHECK(logged(real_files_on ? "scan for 8 s" : "scan for 1 s") && logged("heard LE 11:22:33:44:55:66 rssi -60 name Hi") && logged("heard LE 06:05:04:03:02:01 rssi -80") &&
			    logged("heard classic 0f:0e:0d:0c:0b:0a rssi -50") && logged("inquiry complete") && logged("scan done: 3 reports from 3 addresses"),
			    "what was heard: %s", log_text);
			CHECK(logged("bt-wcn: result: reached look clocks power uart firmware address"), "summary: %s", log_text);
		}
		if (!strcmp(scenario, "quiesce_after")) {
			unsigned calls = rpmh_calls, writes = gcc_writes + model.writes + se_writes;

			hakios_bluetooth_quiesce();
			CHECK(calls == rpmh_calls && writes == gcc_writes + model.writes + se_writes, "a quiesce after the run does nothing");
		}
	}
 end:
	CHECK(garbled == 0, "every command the chip was meant to read went at a true 115200 (the model's %ux engine): %u did not", model_os, garbled);
	CHECK(!unexpected && !model.elsewhere, "all traffic inside the models (%u unexpected, %u elsewhere)", unexpected, model.elsewhere);
	fprintf(stderr, "%-24s %s\n", scenario, failures ? "FAILED" : "ok");
	if (failures || getenv("BT_LOG")) {
		fprintf(stderr, "%s\n", log_text);          /* (BT_LOG=1: the scenario's log, whatever came of it) */
	}
	return failures ? 1 : 0;
}
