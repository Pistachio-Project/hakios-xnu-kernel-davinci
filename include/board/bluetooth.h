/*
 * Bluetooth on a WCN3990 (the Qualcomm radio chip of an SM7150 phone, UART to the SoC, power by regulators only): what
 * board/bluetooth.c needs that is plain data and arithmetic -- the controller's commands and the events it answers
 * with, the configuration file (NVM) it is given and the three bytes of it that are changed for a first run, the
 * names of its firmware files, the clock controller's DFS table of the serial engine's clock, the stages a run goes
 * through. Pure: no hardware, no locks; a test runs these on a host (workbench/bluetooth_test.c).
 *
 * Where it comes from: Linux drivers/bluetooth/btqca.{c,h} and hci_qca.c (what the WCN3990 is sent and how its files
 * are named), drivers/clk/qcom/clk-rcg2.c (the DFS registers of a serial engine's clock), the Bluetooth Core
 * specification (HCI commands and events). The WCN3990 specifics -- the tags of its configuration file, the command
 * that sets its address -- were written down from memory of those and from the bytes of the file the phone's chip
 * uses (linux-firmware's qca/crnv21.bin), not from a datasheet: bluetooth.c says in its log what it found, so that
 * a run on the phone settles what here is a guess.
 */
#ifndef _SYS_BOARD_BLUETOOTH_H
#define _SYS_BOARD_BLUETOOTH_H

#include <stdbool.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>    /* snprintf (the kernel has no <stdio.h>) */
#else
#include <stdio.h>
#endif
#include <string.h>

/* ---- the stages of a run (boot-arg bt_wcn=LEVEL) ------------------------------------------------------------------ */

enum btw_step {
	BTW_LOOK     = 1u << 0,         /* read: the clock controller, the pins, the engine if its clocks are on */
	BTW_CLOCKS   = 1u << 1,         /* the engine's clocks voted and its source set; the engine read (nothing powered) */
	BTW_POWER    = 1u << 2,         /* the chip's regulators and reference clock on */
	BTW_UART     = 1u << 3,         /* the UART set up and HCI_Reset answered, the version asked */
	BTW_FIRMWARE = 1u << 4,         /* the patch and the (changed) configuration sent, HCI_Reset after them */
	BTW_ADDRESS  = 1u << 5,         /* the address written and read back */
	BTW_HANDOVER = 1u << 6,         /* the controller left powered and handed to Darwin's bluetoothd (board/bt_host.c) */
};

/* LEVEL -1 looks only; 1 adds the clocks and reads the engine; 2 powers the chip and talks to its ROM; 3 gives it its
 * firmware and its address; 4 does all of 3 and then hands the powered controller to Darwin. Anything else: nothing is
 * done (0). */
static inline unsigned
btw_steps(int level)
{
	switch (level) {
	case -1:
		return BTW_LOOK;
	case 1:
		return BTW_LOOK | BTW_CLOCKS;
	case 2:
		return BTW_LOOK | BTW_CLOCKS | BTW_POWER | BTW_UART;
	case 3:
		return BTW_LOOK | BTW_CLOCKS | BTW_POWER | BTW_UART | BTW_FIRMWARE | BTW_ADDRESS;
	case 4:
		return BTW_LOOK | BTW_CLOCKS | BTW_POWER | BTW_UART | BTW_FIRMWARE | BTW_ADDRESS | BTW_HANDOVER;
	default:
		return 0;
	}
}

#define BTW_SCAN_MOST   30      /* seconds of listening at the most: bt_wcn_scan= above it is brought down to it */

static inline unsigned
btw_scan_seconds(int asked)
{
	return asked <= 0 ? 0 : asked > BTW_SCAN_MOST ? BTW_SCAN_MOST : (unsigned)asked;
}

/* how the configuration is treated (bt_wcn_nvm=) */
#define BTW_NVM_FIRST_RUN       0       /* 115200 baud, no in-band sleep, no software flow control */
#define BTW_NVM_STOCK           1       /* the file as it is: the controller may leave for 3.2 Mbaud */
#define BTW_NVM_KEEP_FLOW       2       /* as the first, but the software flow control bit left as the file has it */

/* ---- HCI commands --------------------------------------------------------------------------------------------- */

#define BTW_OP_INQUIRY          0x0401u
#define BTW_OP_INQUIRY_CANCEL   0x0402u
#define BTW_OP_SET_EVENT_MASK   0x0c01u
#define BTW_OP_RESET            0x0c03u
#define BTW_OP_WRITE_INQ_MODE   0x0c45u
#define BTW_OP_READ_LOCAL_VER   0x1001u
#define BTW_OP_READ_BD_ADDR     0x1009u
#define BTW_OP_LE_SCAN_PARAMS   0x200bu
#define BTW_OP_LE_SCAN_ENABLE   0x200cu
#define BTW_OP_QCA_EDL          0xfc00u
#define BTW_OP_QCA_WRITE_BDADDR 0xfc14u         /* Qualcomm's: Linux btqca qca_set_bdaddr(), parameters the address, high byte first */

/*
 * The power pulses of a WCN3990 (Linux hci_qca.c qca_regulator_init() / qca_send_power_pulse(), for every wcn399x, at every power
 * on): each is ONE byte sent with the UART's hardware flow control off and RTS deasserted (hci_uart_set_flow_control(hu, true)),
 * waited for until it has left, then flow control and RTS back on before the sleep. Upstream says an external circuit at the
 * host's TX pin (the chip's RX) decodes them by the baud rate they are sent at. The order (qca_regulator_init):
 *   1. the UART to 2400 baud (host_set_baudrate);                      2. OFF = 0xc0, wait until sent, sleep 1-10 ms;
 *   3. 115200 baud (qca_set_speed(QCA_INIT_SPEED));                   4. ON  = 0xfc, wait until sent, sleep 100 ms (boot);
 *   5. close and open the port again ("RTS/CTS synchronization issues" otherwise), hardware flow control ON;
 *   6. the first command (qca_setup: the version request, later the baud rate by a vendor command).
 * Power off (qca_power_off): 2400 baud, OFF = 0xc0, then the regulators. The bytes and the baud rates are from memory of
 * upstream, not verified on the phone: Android's own driver for this chip (reference tree drivers/bluetooth/bluetooth-power.c)
 * only sets the regulators and the reference clock, and its vendor library is not in the tree.
 */
#define BTW_PULSE_ON            0xfc
#define BTW_PULSE_OFF           0xc0
#define BTW_BAUD_PULSE          2400
#define BTW_BAUD_INIT           115200
#define BTW_PULSE_OFF_SETTLE_MS 5               /* upstream usleep_range(1000, 10000) after OFF */
#define BTW_PULSE_BOOT_MS       100             /* upstream msleep(100) after ON, "time to boot" */

/* The pulses are what Linux does for a wcn399x every time, so they are the default from the level that powers the chip (bt_wcn_pulse=0 turns them off). */
static inline bool
btw_pulse_default(int level)
{
	return level >= 2;
}

/*
 * The serial engine's divider (GENI_SER_M_CLK_CFG/S_CLK_CFG, CLK_DIV_VALUE: bits 15:4 of the register, 1..4095) that makes BAUD
 * from SOURCE_HZ with SAMPLING (16 or 32) clocks to a bit: baud = source / (sampling x divider). 0 when no divider gives
 * the baud within 2 percent (a UART's tolerance): too fast for the source, or too slow for 12 bits. 7.3728 MHz gives 2400
 * baud exactly, with 192 (sampling 16) or 96 (32); the 19.2 MHz crystal gives it with 500 or 250.
 */
#define BTW_DIV_MAX             4095
static inline unsigned
btw_uart_divider(uint32_t source_hz, unsigned baud, unsigned sampling)
{
	uint64_t per_div = (uint64_t)baud * sampling, div, rate, error;

	if (source_hz == 0 || per_div == 0) {
		return 0;
	}
	div = (source_hz + per_div / 2) / per_div;
	if (div == 0 || div > BTW_DIV_MAX) {
		return 0;
	}
	rate = source_hz / (div * sampling);
	error = rate > baud ? rate - baud : baud - rate;
	return error * 50 <= baud ? (unsigned)div : 0;
}

/*
 * The serial engine's packing (GENI_TX/RX_PACKING_CFG0/1): how a FIFO word's bits become the characters the serializer sends, Linux's
 * se_get_packing_config() (drivers/platform/msm/qcom-geni-se.c) for BPW bits a character and WORDS characters a FIFO word. Each vector is
 * start index [9:5], direction [4] (1: from the start index down), length - 1 [3:1], stop [0]; two vectors a register, ten bits apart.
 * A UART sends its characters low bit first: msm_geni_serial.c asks (8, 4, false) -- start bits 0, 8, 16, 24, counting up: 0x4380e and
 * 0xc3e0e. (8, 4, true) is what I2C and SPI take (start 7, 15, 23, 31, counting down: 0x7f8fe and 0xffefe, the values geni_i2c.h and
 * geni_spi.h write and that work on the phone). A start index of 7 counting UP sends a FIFO word's bits 7..14 as the first character:
 * every byte shifted by seven bits -- the engine's loopback still gives back as many bytes, but not the same ones.
 */
static inline void
btw_geni_packing(unsigned bpw, unsigned words, bool msb_to_lsb, uint32_t cfg[2])
{
	uint32_t v[4] = { 0, 0, 0, 0 };
	int temp = (int)bpw, start = msb_to_lsb ? (int)bpw - 1 : 0, idx = start, delta = msb_to_lsb ? -8 : 8;
	unsigned ceil = (bpw + 7) & ~7u, iter = ceil * words / 8;

	cfg[0] = cfg[1] = 0;
	if (bpw == 0 || iter == 0 || iter > 4) {
		return;
	}
	for (unsigned i = 0; i < iter; i++) {
		int len = temp < 8 ? temp - 1 : 7;

		v[i] = ((uint32_t)idx << 5) | ((msb_to_lsb ? 1u : 0u) << 4) | ((uint32_t)len << 1);
		if (temp - 8 <= 0) {
			idx = (int)(i + 1) * 8 + start;
			temp = (int)bpw;
		} else {
			idx += delta;
			temp -= 8;
		}
	}
	v[iter - 1] |= 1;
	cfg[0] = v[0] | (v[1] << 10);
	cfg[1] = v[2] | (v[3] << 10);
}

/* the baud rate a divider gives */
static inline uint32_t
btw_uart_baud(uint32_t source_hz, unsigned divider, unsigned sampling)
{
	return divider && sampling ? (uint32_t)(source_hz / ((uint64_t)divider * sampling)) : 0;
}

/* One H4 command into OUT (ROOM bytes): its length; 0 when the parameters do not fit or are more than a command has. */
static inline unsigned
btw_command(uint8_t *out, unsigned room, uint16_t opcode, const uint8_t *params, unsigned count)
{
	if (count > 255 || room < 4 + count) {
		return 0;
	}
	out[0] = 1;
	out[1] = (uint8_t)opcode;
	out[2] = (uint8_t)(opcode >> 8);
	out[3] = (uint8_t)count;
	if (count) {
		memcpy(out + 4, params, count);
	}
	return 4 + count;
}

/* an address as people write it (aa:bb:cc:dd:ee:ff, ADDR[0] first) and as the controller takes it (ff first) */
static inline void
btw_wire_address(uint8_t wire[6], const uint8_t display[6])
{
	for (unsigned i = 0; i < 6; i++) {
		wire[i] = display[5 - i];
	}
}

/* An address worth giving a controller: not all zeros, not all ones, and not a group address (the first byte's low bit). */
static inline bool
btw_address_usable(const uint8_t display[6])
{
	bool zero = true, ones = true;

	for (unsigned i = 0; i < 6; i++) {
		zero = zero && display[i] == 0;
		ones = ones && display[i] == 0xff;
	}
	return !zero && !ones && !(display[0] & 1);
}

static inline void
btw_address_text(char *out, unsigned room, const uint8_t display[6])
{
	snprintf(out, room, "%02x:%02x:%02x:%02x:%02x:%02x", display[0], display[1], display[2], display[3], display[4], display[5]);
}

/*
 * The Qualcomm command that sets the address: ADDR as people write it, and sent that way -- the high byte first. Linux's
 * qca_set_bdaddr() reverses its little-endian bdaddr_t before sending (baswap; commit "Bluetooth: qca: fix device-address
 * endianness": the non-ROME chips, which use 0xfc14, take the address big-endian, unlike ROME's 0xfc0b NVM write). The
 * read-back (Read_BD_ADDR, low byte first as every HCI address) says whether the chip took it so.
 */
static inline unsigned
btw_write_address(uint8_t *out, unsigned room, const uint8_t display[6])
{
	return btw_command(out, room, BTW_OP_QCA_WRITE_BDADDR, display, 6);
}

/* LE Set Scan Parameters: active scan, 16 ms window and interval (0x10 x 0.625 ms), public address, accept all */
static inline unsigned
btw_le_scan_params(uint8_t *out, unsigned room)
{
	static const uint8_t p[] = { 1, 0x10, 0, 0x10, 0, 0, 0 };

	return btw_command(out, room, BTW_OP_LE_SCAN_PARAMS, p, sizeof(p));
}

static inline unsigned
btw_le_scan_enable(uint8_t *out, unsigned room, bool on)
{
	const uint8_t p[] = { on, 0 };          /* (duplicates not filtered) */

	return btw_command(out, room, BTW_OP_LE_SCAN_ENABLE, p, sizeof(p));
}

/* Set Event Mask: the default's, and the LE Meta event (bit 61), and the extended inquiry result (bit 46), without which
 * a scan hears nothing */
static inline unsigned
btw_event_mask(uint8_t *out, unsigned room)
{
	const uint64_t mask = 0x00001fffffffffffull | (1ull << 61) | (1ull << 46);
	uint8_t p[8];

	for (unsigned i = 0; i < 8; i++) {
		p[i] = (uint8_t)(mask >> (8 * i));
	}
	return btw_command(out, room, BTW_OP_SET_EVENT_MASK, p, sizeof(p));
}

/* Inquiry: the general access code, LENGTH x 1.28 s, no limit on the responses */
static inline unsigned
btw_inquiry(uint8_t *out, unsigned room, uint8_t length)
{
	const uint8_t p[] = { 0x33, 0x8b, 0x9e, length, 0 };

	return btw_command(out, room, BTW_OP_INQUIRY, p, sizeof(p));
}

/* ---- HCI events ----------------------------------------------------------------------------------------------- */

/* an answer to a command: a Command Complete (0x0e) or Command Status (0x0f) */
struct btw_answer {
	uint16_t opcode;
	uint8_t status;
	bool complete;                  /* Command Complete (it has return parameters after the status) */
	const uint8_t *params;          /* after the status of a Command Complete */
	unsigned count;
};

static inline bool
btw_answer_parse(const uint8_t *e, unsigned n, struct btw_answer *a)
{
	if (n < 3 || e[0] != 4 || e[2] + 3u > n) {
		return false;
	}
	if (e[1] == 0x0e && e[2] >= 4) {
		a->opcode = (uint16_t)(e[4] | e[5] << 8);
		a->status = e[6];
		a->complete = true;
		a->params = e + 7;
		a->count = e[2] - 4u;
		return true;
	}
	if (e[1] == 0x0f && e[2] == 4) {
		a->opcode = (uint16_t)(e[5] | e[6] << 8);
		a->status = e[3];
		a->complete = false;
		a->params = e + 7;
		a->count = 0;
		return true;
	}
	return false;
}

/* the version of Qualcomm's EDL_PATCH_GETVER answer: a vendor event, or a Command Complete of 0xfc00 */
struct btw_version {
	uint32_t product;
	uint16_t patch, rom;
	uint32_t soc_id;
};

/* 1 parsed, 0 not a version answer, -1 a version answer too short to hold one */
static inline int
btw_version_parse(const uint8_t *e, unsigned n, struct btw_version *v)
{
	unsigned at;
	const uint8_t *p;

	if (n >= 5 && e[0] == 4 && e[1] == 0xff && e[3] == 0 && (e[4] == 2 || e[4] == 0x19)) {
		at = 5;
	} else if (n >= 7 && e[0] == 4 && e[1] == 0x0e && e[4] == 0 && e[5] == 0xfc && e[6] == 0) {
		/* Linux's edl_hst_event_hdr: status, sub-code 0x19, length, then the version; a bare version straight after the status is read as well */
		at = (n >= 9 && e[7] == 0x19) ? 9 : 7;
	} else {
		return 0;
	}
	if (n < at + 12) {
		return -1;
	}
	p = e + at;
	v->product = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
	v->patch = (uint16_t)(p[4] | p[5] << 8);
	v->rom = (uint16_t)(p[6] | p[7] << 8);
	v->soc_id = (uint32_t)p[8] | (uint32_t)p[9] << 8 | (uint32_t)p[10] << 16 | (uint32_t)p[11] << 24;
	return 1;
}

/*
 * The number in the firmware files' names (Linux btqca.c: crbtfw%02x.tlv, crnv%02x.bin): btqca makes soc_ver = soc_id << 16 |
 * rom_ver and takes ((soc_ver & 0xf00) >> 4) | (soc_ver & 0xf), so it is the ROM VERSION's (struct btw_version .rom) two low
 * nibbles of its 12 bits -- 0x201 is 0x21, the WCN3990 version 2.1. Not the SoC id: a WCN3990 says 0x40010214 there.
 */
static inline unsigned
btw_rom_number(uint32_t rom_version)
{
	return ((rom_version & 0xf00) >> 4) | (rom_version & 0xf);
}

static inline void
btw_firmware_names(uint32_t rom_version, char *patch, char *nvm, unsigned room)
{
	snprintf(patch, room, "crbtfw%02x.tlv", btw_rom_number(rom_version));
	snprintf(nvm, room, "crnv%02x.bin", btw_rom_number(rom_version));
}

/*
 * The controller's answer to a TLV segment (0xfc00, sub-command 0x1e), as Linux's btqca.c reads it: a vendor event (0xff) whose parameters
 * are cresp 0x00 (EDL_CMD_REQ_RES_EVT), rtype 0x04 (EDL_TVL_DNLD_RES_EVT) and the result -- 04 ff 03 00 04 00; the older assumption that the
 * rtype is the request's own 0x1e is taken as well -- or a Command Complete of 0xfc00 whose status is followed by the sub-code 0x1e
 * (hst_tlv_send_segment_sync: status, 0x1e). 1 taken, -1 refused, 0 not an answer to a segment (another event, passed over).
 */
#define BTW_EDL_TLV_DNLD_RES    0x04
#define BTW_EDL_TLV_REQ         0x1e

static inline int
btw_segment_answer(const uint8_t *e, unsigned n)
{
	if (n >= 6 && e[0] == 4 && e[1] == 0xff && e[2] >= 3 && e[3] == 0x00 && (e[4] == BTW_EDL_TLV_DNLD_RES || e[4] == BTW_EDL_TLV_REQ)) {
		return e[5] == 0 ? 1 : -1;
	}
	if (n >= 7 && e[0] == 4 && e[1] == 0x0e && e[2] >= 4 && e[4] == (uint8_t)BTW_OP_QCA_EDL && e[5] == (uint8_t)(BTW_OP_QCA_EDL >> 8)) {
		if (e[2] >= 5 && n >= 8 && e[7] != BTW_EDL_TLV_REQ) {
			return 0;       /* another request's (the version's 0x19) */
		}
		return e[6] == 0 ? 1 : -1;
	}
	return 0;
}

/* ---- what a scan hears --------------------------------------------------------------------------------------- */

struct btw_heard {
	uint8_t address[6];             /* as people write it */
	uint8_t kind;                   /* LE: the report's event type; classic: 0xff */
	int8_t rssi;                    /* dBm; 127: none given */
	uint8_t name[16];               /* the local name, if the advertisement or the inquiry's data has one (0 ended) */
};

/* the name in advertising or extended inquiry data (AD type 0x08 shortened, 0x09 complete), into NAME (ROOM bytes) */
static inline void
btw_ad_name(const uint8_t *d, unsigned n, uint8_t *name, unsigned room)
{
	unsigned at = 0;

	name[0] = 0;
	while (at + 1 < n) {
		unsigned length = d[at];

		if (length == 0 || at + 1 + length > n) {
			return;
		}
		if ((d[at + 1] == 0x08 || d[at + 1] == 0x09) && length >= 2) {
			unsigned take = length - 1 < room - 1 ? length - 1 : room - 1;

			for (unsigned i = 0; i < take; i++) {
				uint8_t c = d[at + 2 + i];

				name[i] = c >= 0x20 && c < 0x7f ? c : '?';
			}
			name[take] = 0;
			return;
		}
		at += 1 + length;
	}
}

/* LE Advertising Report (LE Meta event 0x3e, subevent 2): up to MAX reports into OUT; how many, a malformed one ending the list */
static inline unsigned
btw_le_reports(const uint8_t *e, unsigned n, struct btw_heard *out, unsigned max)
{
	unsigned at = 5, count, got = 0;

	if (n < 5 || e[0] != 4 || e[1] != 0x3e || e[2] + 3u > n || e[3] != 2) {
		return 0;
	}
	n = e[2] + 3u;
	count = e[4];
	while (got < count && got < max) {
		unsigned length;

		if (at + 9 > n) {
			break;
		}
		length = e[at + 8];
		if (at + 9 + length + 1 > n) {
			break;
		}
		out[got].kind = e[at];
		for (unsigned i = 0; i < 6; i++) {
			out[got].address[i] = e[at + 7 - i];
		}
		btw_ad_name(e + at + 9, length, out[got].name, sizeof(out[got].name));
		out[got].rssi = (int8_t)e[at + 9 + length];
		got++;
		at += 9 + length + 1;
	}
	return got;
}

/*
 * Inquiry results: 0x02 (no RSSI), 0x22 (with it), 0x2f (extended, one response with its data); up to MAX into OUT. The
 * first two list their fields by kind, all the addresses first (Core Vol 4 E 7.7.2, 7.7.33).
 */
static inline unsigned
btw_inquiry_results(const uint8_t *e, unsigned n, struct btw_heard *out, unsigned max)
{
	unsigned count, got = 0, each;

	if (n < 4 || e[0] != 4 || e[2] + 3u > n) {
		return 0;
	}
	n = e[2] + 3u;
	if (e[1] == 0x2f) {
		if (e[3] != 1 || n < 4 + 6 + 1 + 1 + 3 + 2 + 1 || max < 1) {
			return 0;
		}
		for (unsigned i = 0; i < 6; i++) {
			out[0].address[i] = e[4 + 5 - i];
		}
		out[0].kind = 0xff;
		out[0].rssi = (int8_t)e[4 + 6 + 1 + 1 + 3 + 2];
		out[0].name[0] = 0;
		if (n > 4 + 14) {
			btw_ad_name(e + 4 + 14, n - (4 + 14), out[0].name, sizeof(out[0].name));
		}
		return 1;
	}
	if (e[1] != 0x02 && e[1] != 0x22) {
		return 0;
	}
	count = e[3];
	each = 6 + 1 + 1 + (e[1] == 0x22 ? 0 : 1) + 3 + 2 + (e[1] == 0x22 ? 1 : 0);        /* 14 either way */
	if (count == 0 || 4u + count * each > n) {
		return 0;
	}
	for (unsigned k = 0; k < count && got < max; k++, got++) {
		for (unsigned i = 0; i < 6; i++) {
			out[got].address[i] = e[4 + 6 * k + 5 - i];
		}
		out[got].kind = 0xff;
		out[got].name[0] = 0;
		out[got].rssi = e[1] == 0x22 ? (int8_t)e[4 + (each - 1) * count + k] : 127;
	}
	return got;
}

/* ---- the controller's configuration file (crnv21.bin) ---------------------------------------------------------- */

/*
 * The file: a header word (type in the low byte, the length of the rest in the three above; the WCN3990's is type 4), then
 * sections of the same shape; the one of type 2 holds records of 12 bytes' header -- tag u16, length u16, 8 bytes
 * reserved -- and their data. (A file that is a type 2 section on its own, as the older chips', is read as well.) The
 * tags this run changes: 17 (the transport: data[0] flags with 0x80 the software flow control, data[2] the baud
 * rate's code), 27 (data[0] 1: in-band sleep on), and 2 (the address the file carries), which is only looked at.
 */
#define BTW_TAG_ADDRESS 2
#define BTW_TAG_TRANSPORT 17
#define BTW_TAG_SLEEP   27
#define BTW_BAUD_115200 0
#define BTW_BAUD_3200000 0x11           /* (btqca.h: QCA_BAUDRATE_3200000) */
#define BTW_NVM_RECORDS_MOST 512        /* a bound on the walk, whatever the file says */

struct btw_nvm {
	bool ok;                        /* a file of this shape: its header's length is what the file has */
	uint8_t type;                   /* the header word's type */
	unsigned records;               /* how many records were walked */
	int32_t address, transport, sleep;      /* file offset of each tag's data; -1 when absent or too short to hold what is read */
};

static inline uint32_t
btw_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
btw_nvm_records(const uint8_t *d, uint32_t start, uint32_t end, struct btw_nvm *n)
{
	uint32_t at = start;

	while (at + 12 <= end && n->records < BTW_NVM_RECORDS_MOST) {
		unsigned tag = (unsigned)(d[at] | d[at + 1] << 8), length = (unsigned)(d[at + 2] | d[at + 3] << 8);

		if (at + 12 + length > end) {
			return;                 /* a record that runs past its section: the walk stops, what it found stays */
		}
		n->records++;
		if (tag == BTW_TAG_ADDRESS && length >= 6 && n->address < 0) {
			n->address = (int32_t)(at + 12);
		} else if (tag == BTW_TAG_TRANSPORT && length >= 3 && n->transport < 0) {
			n->transport = (int32_t)(at + 12);
		} else if (tag == BTW_TAG_SLEEP && length >= 1 && n->sleep < 0) {
			n->sleep = (int32_t)(at + 12);
		}
		at += 12 + length;
	}
}

static inline struct btw_nvm
btw_nvm_scan(const uint8_t *d, uint32_t size)
{
	struct btw_nvm n = { false, 0, 0, -1, -1, -1 };
	uint32_t word, length, end;

	if (d == NULL || size < 16) {
		return n;
	}
	word = btw_le32(d);
	length = word >> 8;
	n.type = (uint8_t)word;
	if (length == 0 || length > size - 4) {
		return n;
	}
	n.ok = true;
	end = 4 + length;
	if (n.type == 2) {
		btw_nvm_records(d, 4, end, &n);
		return n;
	}
	for (uint32_t at = 4; at + 4 <= end;) {
		uint32_t section = btw_le32(d + at), body = section >> 8;

		if (body == 0 || at + 4 + body > end) {
			break;
		}
		if ((section & 0xff) == 2) {
			btw_nvm_records(d, at + 4, at + 4 + body, &n);
		}
		at += 4 + body;
	}
	return n;
}

/* What patching a copy changed, for the log: the three bytes of tag 17 and the one of tag 27, before and after */
struct btw_patched {
	bool transport, sleep;
	uint8_t transport_before[3], transport_after[3];
	uint8_t sleep_before, sleep_after;
};

/*
 * Patch COPY (a copy of the file, SIZE bytes, scanned as N) for MODE (BTW_NVM_*): the baud code of tag 17 to BAUD_CODE (BTW_BAUD_115200
 * for a first run: see btw_baud_code()), its software flow control bit off (not for BTW_NVM_KEEP_FLOW), tag 27's in-band sleep off.
 * BTW_NVM_STOCK changes nothing. The offsets are checked against SIZE again here, whoever made N.
 * (Linux's qca_tlv_check_data writes tag 17's data[2] for the WCN3990; the phone's file has "82 01 11 08 04 14 28 02 15" there, data[2]
 * 0x11 being the 3.2 Mbaud the Android side runs the chip at. Upstream's later chips (WCN3991 and on) put the code elsewhere in the tag;
 * that is not known for this file and is not touched: the bytes after the third are left as they are.)
 */
static inline struct btw_patched
btw_nvm_patch(uint8_t *copy, uint32_t size, const struct btw_nvm *n, int mode, uint8_t baud_code)
{
	struct btw_patched r;

	memset(&r, 0, sizeof(r));
	if (n->transport >= 0 && (uint32_t)n->transport + 3 <= size) {
		memcpy(r.transport_before, copy + n->transport, 3);
		memcpy(r.transport_after, copy + n->transport, 3);
		r.transport = true;
		if (mode != BTW_NVM_STOCK) {
			if (mode != BTW_NVM_KEEP_FLOW) {
				copy[n->transport] &= (uint8_t)~0x80;
			}
			copy[n->transport + 2] = baud_code;
			memcpy(r.transport_after, copy + n->transport, 3);
		}
	}
	if (n->sleep >= 0 && (uint32_t)n->sleep < size) {
		r.sleep = true;
		r.sleep_before = r.sleep_after = copy[n->sleep];
		if (mode != BTW_NVM_STOCK) {
			copy[n->sleep] = 0;
			r.sleep_after = 0;
		}
	}
	return r;
}

/* The baud code the file asks for in tag 17 (the third byte of its data), as the file stands in COPY; -1 when the file has no such tag. */
static inline int
btw_nvm_baud_code(const uint8_t *copy, uint32_t size, const struct btw_nvm *n)
{
	if (n->transport < 0 || (uint32_t)n->transport + 3 > size) {
		return -1;
	}
	return copy[n->transport + 2];
}

/* The sections of a configuration file, for the log: type, where its body starts, its length. How many (the first MAX are filled). */
struct btw_section {
	uint8_t type;
	uint32_t at, body;
};

static inline unsigned
btw_nvm_sections(const uint8_t *d, uint32_t size, struct btw_section *out, unsigned max)
{
	unsigned count = 0;
	uint32_t end;

	if (d == NULL || size < 8 || d[0] == 2) {
		return 0;               /* (a file that is a type 2 section on its own has none inside it) */
	}
	end = 4 + (btw_le32(d) >> 8);
	if (end > size) {
		end = size;
	}
	for (uint32_t at = 4; at + 4 <= end;) {
		uint32_t section = btw_le32(d + at), body = section >> 8;

		if (body == 0 || at + 4 + body > end) {
			break;
		}
		if (count < max) {
			out[count].type = (uint8_t)section;
			out[count].at = at + 4;
			out[count].body = body;
		}
		count++;
		at += 4 + body;
	}
	return count;
}

/* ---- the serial engine's clock: its DFS table -------------------------------------------------------------- */

/*
 * Linux clk-rcg2.c: a serial engine's root clock generator with DFS on (bit 0 of the register at +0x14) takes its
 * frequency from one of the perf levels that the boot software wrote, chosen by the engine's own GENI_CLK_SEL; the
 * level's configuration is the register at 0x1c + 4 x level, its M at 0x5c + 4 x level, its N at 0x9c + 4 x level.
 */
#define BTW_DFS_CMD             0x14
#define BTW_DFS_CFG(level)      (0x1c + 4 * (level))
#define BTW_DFS_M(level)        (0x5c + 4 * (level))
#define BTW_DFS_N(level)        (0x9c + 4 * (level))
#define BTW_DFS_LEVELS          8

static inline bool
btw_dfs_enabled(uint32_t cmd_dfsr)
{
	return (cmd_dfsr & 1) != 0;
}

/* The rate of an RCG configuration word with its M and N registers (the clock controller's own parents: index 0 the
 * 19.2 MHz crystal, 1 GPLL0 at 600 MHz, 6 GPLL0's even output, 300 MHz); 0 when its source is none of those. */
static inline uint32_t
btw_rcg_hz(uint32_t cfg, uint32_t m, uint32_t n_register)
{
	unsigned source = (cfg >> 8) & 7, hid = cfg & 0x1f, mode = (cfg >> 12) & 3;
	uint64_t rate = source == 0 ? 19200000ull : source == 1 ? 600000000ull : source == 6 ? 300000000ull : 0;
	uint32_t n = ((~n_register) & 0xffff) + (m & 0xffff);

	if (rate == 0) {
		return 0;
	}
	if (hid != 0) {
		rate = rate * 2 / (hid + 1);
	}
	if (mode != 0 && n != 0) {
		rate = rate * (m & 0xffff) / n;
	}
	return (uint32_t)rate;
}

/* The level of the table whose rate is HZ (within one hertz), or -1. */
static inline int
btw_dfs_find(const uint32_t cfg[BTW_DFS_LEVELS], const uint32_t m[BTW_DFS_LEVELS], const uint32_t n[BTW_DFS_LEVELS], uint32_t hz)
{
	for (int i = 0; i < BTW_DFS_LEVELS; i++) {
		uint32_t rate = btw_rcg_hz(cfg[i], m[i], n[i]);

		if (rate != 0 && rate + 1 >= hz && rate <= hz + 1) {
			return i;
		}
	}
	return -1;
}

/*
 * The baud probe (boot-arg bt_wcn_probe=1, a diagnostic: off by default). What the engine really does at a divider, measured, and
 * what the chip really sends, read off its line: the plain arithmetic of it, tested on a host.
 */

/* The baud rate a transfer of BYTES (8N1, ten bits each) that took NS nanoseconds ran at; 0 for no time. */
static inline uint32_t
btw_measured_baud(unsigned bytes, uint64_t ns)
{
	return ns ? (uint32_t)(((uint64_t)bytes * 10 * 1000000000ull + ns / 2) / ns) : 0;
}

/* The baud rate a pulse of WIDTH_NS nanoseconds is one bit of; 0 for none. */
static inline uint32_t
btw_pulse_baud(uint64_t width_ns)
{
	return width_ns ? (uint32_t)((1000000000ull + width_ns / 2) / width_ns) : 0;
}

/* The standard rate a measured one is nearest to, within 5 percent (the rates the chip and its hosts use); 0 for none. */
static inline uint32_t
btw_standard_baud(uint32_t baud)
{
	static const uint32_t rates[] = { 2400, 4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 2000000, 3000000,
	    3200000, 4000000 };
	uint32_t best = 0, best_error = 0xffffffffu;

	for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
		uint32_t error = baud > rates[i] ? baud - rates[i] : rates[i] - baud;

		if (error < best_error) {
			best_error = error;
			best = rates[i];
		}
	}
	return best != 0 && (uint64_t)best_error * 20 <= best ? best : 0;
}

/* The engine's real oversampling (clocks to a bit) from a measurement: the divider was made for SAMPLING and EXPECTED baud, the transfer ran
 * at MEASURED, so the real one is SAMPLING x EXPECTED / MEASURED -- 8, 16, 32 or 64 when it is within 15 percent of one, else 0. */
static inline unsigned
btw_effective_sampling(unsigned sampling, uint32_t expected, uint32_t measured)
{
	static const unsigned known[] = { 8, 16, 32, 64 };
	uint64_t real;

	if (sampling == 0 || expected == 0 || measured == 0) {
		return 0;
	}
	real = ((uint64_t)sampling * expected * 100 + measured / 2) / measured;           /* hundredths */
	for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		uint64_t want = (uint64_t)known[i] * 100, error = real > want ? real - want : want - real;

		if (error * 100 <= want * 15) {
			return known[i];
		}
	}
	return 0;
}

/*
 * A line's edges as a list: T[0..N) the times of its changes (nanoseconds from some start, rising order), LEVEL0 what it was before the first.
 * After edge k it is LEVEL0 xor ((k + 1) & 1). The narrowest complete pulse (between two edges) at LEVEL (0 or 1; -1: either), in
 * nanoseconds; 0 when there is none.
 */
static inline uint32_t
btw_narrowest_pulse(const uint32_t *t, unsigned n, bool level0, int level)
{
	uint32_t best = 0;

	for (unsigned k = 0; k + 1 < n; k++) {
		int after = (level0 ? 1 : 0) ^ (int)((k + 1) & 1);
		uint32_t width = t[k + 1] - t[k];

		if ((level < 0 || level == after) && width != 0 && (best == 0 || width < best)) {
			best = width;
		}
	}
	return best;
}

/*
 * The width of a bit read off the same list when one read went wrong (a pulse cut short by a read that came late): the narrowest width that at least
 * SUPPORT complete pulses at LEVEL share (each within a quarter of it above), as the mean of those pulses; 0 when no width has that many.
 */
static inline uint32_t
btw_repeated_pulse(const uint32_t *t, unsigned n, bool level0, int level, unsigned support)
{
	uint32_t best = 0, best_width = 0;

	for (unsigned i = 0; i + 1 < n; i++) {
		uint32_t w = t[i + 1] - t[i], limit = w + w / 4;
		uint64_t sum = 0;
		unsigned count = 0;

		if (w == 0 || (level >= 0 && level != (((level0 ? 1 : 0) ^ (int)((i + 1) & 1))))) {
			continue;
		}
		for (unsigned k = 0; k + 1 < n; k++) {
			uint32_t v = t[k + 1] - t[k];

			if ((level < 0 || level == (((level0 ? 1 : 0) ^ (int)((k + 1) & 1)))) && v >= w && v <= limit) {
				sum += v;
				count++;
			}
		}
		if (count >= support && (best_width == 0 || w < best_width)) {
			best = (uint32_t)(sum / count);
			best_width = w;
		}
	}
	return best;
}

/* the level of that line AT_NS nanoseconds from the start */
static inline bool
btw_level_at(const uint32_t *t, unsigned n, bool level0, uint32_t at_ns)
{
	unsigned changes = 0;

	while (changes < n && t[changes] <= at_ns) {
		changes++;
	}
	return level0 ^ (changes & 1);
}

/* How many bytes the RX FIFO word just read holds, from the status register read before it (the word's count in bits 24:0; when it is the
 * last word, bit 31, bits 30:28 the valid bytes of it, 0 meaning all four). 0 when the status says a count of more than four (thrown away). */
static inline unsigned
btw_rx_word_bytes(uint32_t status)
{
	if ((status & 0x1ffffffu) == 1 && (status & (1u << 31))) {
		unsigned valid = (status >> 28) & 7;

		return valid > 4 ? 0 : valid ? valid : 4;
	}
	return 4;
}

/* GPLL0 (a Fabia PLL, gcc-sdmmagpie.c: gpll0 and gpll0_out_even) as the registers say: the main output from L_VAL and the fraction, 19.2 MHz
 * reference; and the even output (main over the post divider of USER_CTL_LO bits 11:8: 0 is 1, 1 is 2, 3 is 4, 7 is 8). 0 for a divider the
 * table does not know. */
static inline uint64_t
btw_fabia_main_hz(uint32_t l_val, uint32_t frac)
{
	return 19200000ull * (l_val & 0xffff) + ((19200000ull * (frac & 0xffff)) >> 16);
}

static inline uint64_t
btw_fabia_even_hz(uint32_t l_val, uint32_t frac, uint32_t user_ctl)
{
	switch ((user_ctl >> 8) & 0xf) {
	case 0: return btw_fabia_main_hz(l_val, frac);
	case 1: return btw_fabia_main_hz(l_val, frac) / 2;
	case 3: return btw_fabia_main_hz(l_val, frac) / 4;
	case 7: return btw_fabia_main_hz(l_val, frac) / 8;
	default: return 0;
	}
}

/* ---- the controller's baud rate ------------------------------------------------------------------------------------ */

/*
 * btqca.h's enum qca_baudrate (the code the vendor command 0xfc48 and tag 17's third byte carry): 115200 is 0, then 57600, 38400, 19200,
 * 9600, 230400, 250000, 460800, 500000, 720000, 921600, 1000000, 1250000, 2000000, 3000000, 4000000, 1600000, 3200000 (0x11), 3500000.
 */
#define BTW_BAUD_CODES  19u
#define BTW_OP_QCA_BAUD         0xfc48u         /* btqca.c qca_set_baudrate(): one parameter, the code; the controller changes after it, the host follows */
#define BTW_OP_QCA_LOGGING      0xfc17u         /* btqca.c qca_disable_soc_logging(): parameters 0x14, 0x00 (QCA_DISABLE_LOGGING_SUB_OP) */

/* the baud of CODE, 0 for a code with none */
static inline uint32_t
btw_baud_of_code(unsigned code)
{
	static const uint32_t table[BTW_BAUD_CODES] = { 115200, 57600, 38400, 19200, 9600, 230400, 250000, 460800, 500000, 720000, 921600, 1000000,
	    1250000, 2000000, 3000000, 4000000, 1600000, 3200000, 3500000 };

	return code < BTW_BAUD_CODES ? table[code] : 0;
}

/* the code of BAUD, -1 for a rate with none */
static inline int
btw_baud_code(uint32_t baud)
{
	for (unsigned i = 0; baud != 0 && i < BTW_BAUD_CODES; i++) {
		if (btw_baud_of_code(i) == baud) {
			return (int)i;
		}
	}
	return -1;
}

/*
 * The serial engine's root clock generator (gcc_qupv3_wrap0_s3_clk_src, gcc-sdmmagpie.c's qup table, the same rates as gcc-sdm845's ftbl_gcc_qupv3_wrap0_s0_clk_src):
 * rate = parent x 2 / (HID + 1) x M / N, parent 6 GPLL0_OUT_EVEN (300 MHz) or 1 GPLL0 (600 MHz). The UART needs source = baud x 32 x divider (the phone's engine
 * samples 32 times a bit: logs/011500-run.log), so 3.2 Mbaud wants 102.4 MHz (300 MHz x 128/375), 3 Mbaud 96 MHz (x 8/25), 2 Mbaud 64 MHz (x 16/75),
 * 1 Mbaud 64 MHz with the divider 2, 921600 baud 29.4912 MHz (x 1536/15625), 460800 baud 14.7456 MHz (x 768/15625), 230400 baud the 7.3728 MHz that runs at
 * the start (x 384/15625), 4 Mbaud 128 MHz (600 MHz x 16/75), 3.5 Mbaud 112 MHz (x 28/75). In the register M, N inverted as ~(N - M) and ~N, the
 * configuration word HID | parent << 8 | 2 << 12 (dual edge) as the first entry's is written already.
 */
struct btw_source {
	uint32_t hz;
	uint8_t parent, hid;
	uint16_t m, n;
};

#define BTW_SOURCES     10u

/* entry I of the table, NULL past its end; the first (7.3728 MHz) is the one the bring-up starts with */
static inline const struct btw_source *
btw_source_at(unsigned i)
{
	static const struct btw_source table[BTW_SOURCES] = {
		{ 7372800, 6, 1, 384, 15625 },
		{ 14745600, 6, 1, 768, 15625 },
		{ 29491200, 6, 1, 1536, 15625 },
		{ 48000000, 6, 1, 4, 25 },
		{ 64000000, 6, 1, 16, 75 },
		{ 96000000, 6, 1, 8, 25 },
		{ 102400000, 6, 1, 128, 375 },
		{ 112000000, 6, 1, 28, 75 },
		{ 117964800, 6, 1, 6144, 15625 },
		{ 128000000, 1, 1, 16, 75 },
	};

	return i < BTW_SOURCES ? &table[i] : NULL;
}

/* what an entry really makes from its parent (300 or 600 MHz), exact integer arithmetic: parent x 2 / (hid + 1) x m / n */
static inline uint32_t
btw_source_rate(const struct btw_source *s)
{
	uint64_t parent = s->parent == 1 ? 600000000ull : 300000000ull;

	return s->n ? (uint32_t)(parent * 2 / (s->hid + 1u) * s->m / s->n) : 0;
}

/* The entry that makes BAUD with SAMPLING clocks a bit and a divider the engine takes (btw_uart_divider within 2 percent), the nearest, the slowest source when
 * two are as near; NULL when none does. */
static inline const struct btw_source *
btw_source_for(uint32_t baud, unsigned sampling)
{
	const struct btw_source *best = NULL;
	uint32_t best_error = 0xffffffffu;

	for (unsigned i = 0; i < BTW_SOURCES; i++) {
		const struct btw_source *s = btw_source_at(i);
		unsigned div = btw_uart_divider(s->hz, baud, sampling);
		uint32_t rate, error;

		if (div == 0) {
			continue;
		}
		rate = btw_uart_baud(s->hz, div, sampling);
		error = rate > baud ? rate - baud : baud - rate;
		if (error < best_error) {
			best_error = error;
			best = s;
		}
	}
	return best;
}

/* ---- what the controller sends that nobody asked for -------------------------------------------------------------- */

/*
 * Linux hci_qca.c: "We receive debug logs from chip as an ACL packets. Instead of sending the heavy content of a debug packet to the upper layer and clog it,
 * we are dropping the debug packets" -- QCA_DEBUG_HANDLE 0x2EDC; btqca.c qca_disable_soc_logging() (0xfc17, 0x14, 0x00) turns them off in a WCN3990 / WCN3998.
 * logs/020117-run.log: the first bytes the phone's chip sent after the patch and configuration were 02 dc 2e ed 01 -- H4 ACL, handle 0x2edc, length 0x1ed -- and
 * records of a log after it. H is the four bytes after the packet type: the handle (low 12 bits 0xedc, flags above) and the length; true for a debug packet of up to
 * BTW_DEBUG_LENGTH_MOST bytes, the length in *LENGTH.
 */
#define BTW_DEBUG_HANDLE        0x0edcu
#define BTW_DEBUG_LENGTH_MOST   2048u

static inline bool
btw_debug_acl(const uint8_t h[4], unsigned *length)
{
	unsigned handle = (unsigned)(h[0] | h[1] << 8), len = (unsigned)(h[2] | h[3] << 8);

	if ((handle & 0x0fff) != BTW_DEBUG_HANDLE || len == 0 || len > BTW_DEBUG_LENGTH_MOST) {
		return false;
	}
	*length = len;
	return true;
}

static inline unsigned
btw_baud_command(uint8_t *out, unsigned room, unsigned code)
{
	uint8_t p[1] = { (uint8_t)code };

	return btw_command(out, room, BTW_OP_QCA_BAUD, p, 1);
}

static inline unsigned
btw_logging_off_command(uint8_t *out, unsigned room)
{
	static const uint8_t p[2] = { 0x14, 0x00 };

	return btw_command(out, room, BTW_OP_QCA_LOGGING, p, 2);
}


#endif /* _SYS_BOARD_BLUETOOTH_H */
