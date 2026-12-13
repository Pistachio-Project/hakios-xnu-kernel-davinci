/*
 * Bluetooth between Darwin's bluetoothd and a controller that is not Apple's: H4 packets, and what has to be
 * answered or changed on the way so that bluetoothd, which was written for Broadcom's and Apple's own
 * controllers, takes the controller it finds. Pure: no hardware, no locks; board/bt_host.c does the moving,
 * and a test runs these on a host (workbench/bt_hci_test.c).
 *
 * What bluetoothd asks and what its parsers read was found by HakiOS's MediaTek port (hakios-mt6768,
 * redwood_btsk.c / redwood_mtkbt_skel.c) and by the OnePlus Nord 2 port of iOS built on it
 * (frxncyyy/ios-denniz, piece 0721), both under the Apple Public Source License 2.0, from bluetoothd's own
 * code and the phones' logs. Darwin 27's bluetoothd opens the same things (com.apple.uart.sk.bluetooth,
 * "marconi-bt" or "bluetooth", transport-encoding, local-mac-address).
 */
#ifndef BOARD_BT_HCI_H
#define BOARD_BT_HCI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* H4: a packet's type, then its header; 1 command, 2 ACL data, 3 SCO data, 4 event, 5 ISO data */
#define BT_H4_COMMAND           1
#define BT_H4_ACL               2
#define BT_H4_SCO               3
#define BT_H4_EVENT             4
#define BT_H4_ISO               5
#define BT_H4_MOST              (5 + 0x3fff)    /* the longest packet there is (ISO) */

/* What is answered or changed, a bit each (bt_quirks=, default BT_Q_DEFAULT) */
#define BT_Q_VENDOR             0x01u   /* Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with the data
                                         * bluetoothd's parsers read after the status; never sent to the controller */
#define BT_Q_ERRDATA            0x02u   /* Read/Write Default Erroneous Data Reporting answered (the controller may not have it:
                                         * bluetoothd's HCI initialisation ends with it, and fails without it) */
#define BT_Q_LE_COMMANDS        0x04u   /* Read Local Supported Commands: the LE commands bluetoothd counts on, and the two above, said */
#define BT_Q_VENDOR_EVENTS      0x08u   /* the controller's own vendor events (0xff) not handed on: bluetoothd takes them for Broadcom's */
#define BT_Q_LEGACY_LE          0x10u   /* LE Read Periodic Advertiser List Size answered: the one extended-advertising command of the
                                         * initialisation, after which a controller may refuse legacy LE scanning (Core 5.x, Vol 4 E 3.1.1) */
#define BT_Q_DEFAULT            (BT_Q_VENDOR | BT_Q_ERRDATA | BT_Q_LE_COMMANDS | BT_Q_VENDOR_EVENTS | BT_Q_LEGACY_LE)

/* A whole packet's length from its first bytes: 0 while there are too few of them to say, or for a type there is not */
static inline unsigned
bt_h4_length(const uint8_t *b, unsigned have)
{
	if (have < 1) {
		return 0;
	}
	switch (b[0]) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		return have >= 4 ? 4u + b[3] : 0;
	case BT_H4_ACL:
		return have >= 5 ? 5u + (b[3] | ((unsigned)b[4] << 8)) : 0;
	case BT_H4_EVENT:
		return have >= 3 ? 3u + b[2] : 0;
	case BT_H4_ISO:
		return have >= 5 ? 5u + ((b[3] | ((unsigned)b[4] << 8)) & 0x3fff) : 0;
	default:
		return 0;
	}
}

/*
 * What a host wrote, a run of bytes in a queue of ROOM: the length of the whole packet at its head; 0 while it is not
 * all there yet; -1 when the run cannot be a host's packets (an event, which only a controller sends; a type there is
 * not; a packet longer than the queue, which would never be whole there) and is to be thrown away.
 */
static inline int
bt_h4_from_host(const uint8_t *q, unsigned have, unsigned room)
{
	unsigned n = bt_h4_length(q, have);

	if (have == 0) {
		return 0;
	}
	if (q[0] == BT_H4_EVENT || (have >= 5 && n == 0) || n > room) {
		return -1;
	}
	return n <= have ? (int)n : 0;           /* (n is 0 while its header is not all there) */
}

/* a command's opcode (H4 type 1), 0 for anything else */
static inline uint16_t
bt_opcode(const uint8_t *c, unsigned n)
{
	return n >= 4 && c[0] == BT_H4_COMMAND ? (uint16_t)(c[1] | (c[2] << 8)) : 0;
}

/* Command Complete for OPCODE with status 0 and DATA zero bytes after it, the first FIRST: into EVENT, its length */
static inline unsigned
bt_command_complete(uint8_t *event, unsigned room, uint16_t opcode, unsigned data, int first)
{
	if (room < 7 + data || data > 255 - 4) {
		return 0;
	}
	event[0] = BT_H4_EVENT;
	event[1] = 0x0e;
	event[2] = (uint8_t)(4 + data);
	event[3] = 1;                           /* (the controller may take one more command) */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = 0;
	memset(event + 7, 0, data);
	if (data != 0 && first >= 0) {
		event[7] = (uint8_t)first;
	}
	return 7 + data;
}

/* BYTES as hex, spaced, into OUT (SIZE bytes, always ended): at most MAX of them, then "..." when there are more */
static inline void
bt_hex(char *out, unsigned size, const uint8_t *b, unsigned n, unsigned max)
{
	static const char digits[] = "0123456789abcdef";
	unsigned o = 0, shown = n < max ? n : max;

	if (size == 0) {
		return;
	}
	for (unsigned i = 0; i < shown && o + 4 <= size; i++) {
		if (i != 0) {
			out[o++] = ' ';
		}
		out[o++] = digits[b[i] >> 4];
		out[o++] = digits[b[i] & 15];
	}
	if (n > shown && o + 4 <= size) {
		out[o++] = '.';
		out[o++] = '.';
		out[o++] = '.';
	}
	out[o] = 0;
}

/*
 * The bytes after the status that bluetoothd's reply callback for a vendor command reads (MobileBluetooth's bcm_vsc.c: each
 * reply is read with ByteStream_Read*(), which asserts, or the generic data callback at 0x1000e7c9c which times the command out,
 * when the reply is shorter). Found by reading every callback bluetoothd registers (616 senders), the length they need as the
 * sum of their reads, rounded up to sixteen at least: more than a parser reads is taken as it comes by the callbacks that
 * ignore the data. SUB is the first parameter, by which 0xfce2, 0xfce9, 0xfe2c and 0xfdd0 choose the command; -1: any.
 * What is not here is status only: about 280 opcodes' callbacks read nothing.
 * (Left unresolved: callbacks that read with other assert forms than ByteStream_NumReadBytesAvail, and 0xfce9's "stalled
 * the initialisation" with too much: the table has only the 0xfce9 sub-commands whose callbacks read.)
 */
struct bt_vendor_reply {
	uint16_t op;
	int16_t sub;
	uint8_t data;
};

static inline unsigned
bt_vendor_data(uint16_t op, uint8_t sub)
{
	static const struct bt_vendor_reply replies[] = {
		{ 0xfc48, -1, 16 }, { 0xfc4d, -1, 16 }, { 0xfc61, -1, 16 }, { 0xfce2, 19, 16 }, { 0xfce2, 44, 16 }, { 0xfce2, 46, 16 },
		{ 0xfce2, 47, 16 }, { 0xfce2, 49, 16 }, { 0xfce2, 57, 16 }, { 0xfce2, 61, 16 }, { 0xfce2, 64, 16 }, { 0xfce2, 66, 16 },
		{ 0xfce2, 72, 16 }, { 0xfce2, 73, 16 }, { 0xfce9, 12, 16 }, { 0xfce9, 16, 16 }, { 0xfce9, 17, 16 }, { 0xfce9, 18, 16 },
		{ 0xfce9, 28, 16 }, { 0xfce9, 56, 16 }, { 0xfce9, 57, 16 }, { 0xfce9, 75, 16 }, { 0xfce9, 78, 16 }, { 0xfce9, 88, 16 },
		{ 0xfd1a, -1, 16 }, { 0xfd21, -1, 16 }, { 0xfd23, -1, 16 }, { 0xfd2a, -1, 16 }, { 0xfd2e, -1, 16 }, { 0xfd31, -1, 16 },
		{ 0xfd33, -1, 16 }, { 0xfd3a, -1, 16 }, { 0xfd5d, -1, 16 }, { 0xfd73, -1, 16 }, { 0xfd75, -1, 16 }, { 0xfd97, -1, 16 },
		{ 0xfda4, -1, 16 }, { 0xfdb5, -1, 16 }, { 0xfdd0, 1, 16 }, { 0xfdd0, 2, 16 }, { 0xfdd0, 4, 16 }, { 0xfdd0, 6, 16 },
		{ 0xfdd0, 10, 144 }, { 0xfde1, -1, 16 }, { 0xfdf0, -1, 208 }, { 0xfdf6, -1, 16 }, { 0xfdf9, -1, 16 }, { 0xfdfc, -1, 16 },
		{ 0xfe01, -1, 16 }, { 0xfe07, -1, 16 }, { 0xfe08, -1, 16 }, { 0xfe0a, -1, 16 }, { 0xfe10, -1, 16 }, { 0xfe2c, 1, 16 },
		{ 0xfe2c, 2, 16 }, { 0xfe2c, 3, 16 }, { 0xfe2c, 4, 16 }, { 0xfe2c, 5, 16 }, { 0xfe2c, 6, 16 }, { 0xfe2c, 7, 16 },
		{ 0xfe2c, 12, 16 }, { 0xfe2c, 13, 16 }, { 0xfe2c, 14, 16 }, { 0xfe35, -1, 16 }, { 0xfe37, -1, 16 }, { 0xfe3b, -1, 224 },
		{ 0xfe5a, -1, 176 }, { 0xfe5d, -1, 16 }, { 0xfe61, -1, 32 }, { 0xfe64, -1, 16 }, { 0xfe6e, -1, 16 }, { 0xfe76, -1, 16 },
		{ 0xfe8c, -1, 16 }, { 0xfe8d, -1, 16 }, { 0xfe8e, -1, 16 }, { 0xfe9e, -1, 16 }, { 0xfea1, -1, 16 }, { 0xfeb3, -1, 16 },
		{ 0xfeb9, -1, 16 }, { 0xfebd, -1, 16 }, { 0xff0c, -1, 16 }, { 0xff3c, -1, 16 }, { 0xff3d, -1, 16 }, { 0xff4d, -1, 16 },
		{ 0xff50, -1, 16 }, { 0xff78, -1, 16 }, { 0xff7f, -1, 176 }, { 0xffa3, -1, 16 }, { 0xffa4, -1, 16 }, { 0xffe6, -1, 64 },
		{ 0xfff2, -1, 16 }, { 0xfff8, -1, 16 },
	};
	unsigned any = 0;

	/* what a run has shown or a callback reads exactly */
	if (op == 0xfd1b) {
		return 64;
	}
	if (op == 0xfd48) {
		return 1;
	}
	if (op == 0xfdda) {
		return 4;
	}
	if (op == 0xfeae) {
		return 40;      /* (it checks for 33) */
	}
	if (op == 0xfd9c) {
		return 160;     /* (it checks for 157) */
	}
	if (op == 0xfce2) {
		switch (sub) {
		case 0x15: case 0x36:
			return 16;
		case 0x0d:
			return 8;
		case 0x2d:
			return 4;
		case 0x05: case 0x0a:
			return 1;
		default:
			break;
		}
	}
	for (unsigned i = 0; i < sizeof(replies) / sizeof(replies[0]); i++) {
		if (replies[i].op != op) {
			continue;
		}
		if (replies[i].sub == sub) {
			return replies[i].data;
		}
		if (replies[i].sub < 0) {
			any = replies[i].data;
		}
	}
	return any;
}

/* A hash of a command, its opcode and every parameter byte (never 0: that is an empty slot) */
static inline uint32_t
bt_command_hash(const uint8_t *c, unsigned n)
{
	uint32_t h = 2166136261u;

	for (unsigned i = 1; i < n; i++) {
		h = (h ^ c[i]) * 16777619u;
	}
	return h != 0 ? h : 1;
}

/* Whether H was seen before, and now it has been (a set of SLOTS hashes, open addressing); a full set says "not seen" */
static inline bool
bt_seen_before(uint32_t *set, unsigned slots, uint32_t h)
{
	for (unsigned i = 0; i < slots; i++) {
		uint32_t *at = &set[(h + i) % slots];

		if (*at == h) {
			return true;
		}
		if (*at == 0) {
			*at = h;
			return false;
		}
	}
	return false;
}

/*
 * A command bluetoothd wrote: the answer it gets from the kernel instead of the controller, into EVENT, its length;
 * 0: the command goes to the controller.
 */
static inline unsigned
bt_answer_here(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);

	if (op == 0) {
		return 0;
	}
	if ((op == 0x0c5a || op == 0x0c5b) && (quirks & BT_Q_ERRDATA)) {
		/* Read (0x0c5a): status, then the mode, 0, reporting off -- which is what a controller without it does */
		return bt_command_complete(event, room, op, op == 0x0c5a ? 1 : 0, 0);
	}
	if (op == 0x204a && (quirks & BT_Q_LEGACY_LE)) {
		return bt_command_complete(event, room, op, 1, 0x10);   /* (sixteen, what one such controller said itself) */
	}
	if ((op >> 10) != 0x3f || !(quirks & BT_Q_VENDOR)) {
		return 0;
	}
	/*
	 * A vendor command: done. Its answer has what the command's parser in bluetoothd reads after the status, zeros:
	 * 0xfd1b (calibration) 64 bytes, the first 0x51; 0xfce2 (a family) by its sub-command -- 0x15 and 0x36 (antennas) 16,
	 * 0x0d (profiling statistics, parsed as four 16-bit numbers: bluetoothd aborts with fewer) 8, 0x2d 4, 0x05 and 0x0a 1;
	 * 0xfd48 1; 0xfdda (no parameters) 4: its reply is parsed as a 32-bit number after the status (bcm_vsc.c:343, the assert
	 * of 2026-12-13, found in bluetoothd's callback at 0x10033c4f4; what it means is not known, zero is read as not set);
	 * every other none -- bluetoothd's other vendor callbacks, by far the most, read nothing after the status. More than a parser reads is not harmless: 0xfce9's stalled the initialisation.
	 * The commands whose callback reads data are in bt_vendor_data(), every other answer is the status alone. (0xfdf0 reads
	 * a list of what the chip supports: zeros say nothing is, which bluetoothd has from its own table already.)
	 * (Write_BD_ADDR, 0xfc01, is among them: the controller keeps the address it has.)
	 */
	{
		uint8_t sub = n >= 5 ? c[4] : 0;
		unsigned data = 0;
		int first = -1;

		data = bt_vendor_data(op, sub);
		if (op == 0xfd1b) {
			first = 0x51;
		}
		return bt_command_complete(event, room, op, data, first);
	}
}

/*
 * A packet from the controller, changed in place for bluetoothd: its length after, 0 when it is not to be handed on.
 */
static inline unsigned
bt_rewrite(uint8_t *p, unsigned n, uint32_t quirks)
{
	if (n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0xff && (quirks & BT_Q_VENDOR_EVENTS)) {
		return 0;
	}
	/* Read Local Supported Commands (0x1002): 64 bytes of bits after the status */
	if ((quirks & BT_Q_LE_COMMANDS) && n >= 7 + 64 && p[0] == BT_H4_EVENT && p[1] == 0x0e && p[2] >= 4 + 64 && p[4] == 0x02 &&
	    p[5] == 0x10 && p[6] == 0) {
		static const uint8_t le[4] = { 0xf7, 0xff, 0xff, 0x7f };        /* octets 25 to 28: the LE commands of 4.0 to 4.2 */

		for (unsigned i = 0; i < 4; i++) {
			p[7 + 25 + i] |= le[i];
		}
		p[7 + 24] |= 0x60;                      /* LE Read Buffer Size, LE Read Local Supported Features */
		if (quirks & BT_Q_ERRDATA) {
			p[7 + 18] |= 0x0c;              /* Read/Write Default Erroneous Data Reporting: answered by bt_answer_here() */
		}
	}
	return n;
}

#endif /* BOARD_BT_HCI_H */
