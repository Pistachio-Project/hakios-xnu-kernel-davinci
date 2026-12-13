/*
 * The WCN3990 Bluetooth bring-up's plain parts (include/board/bluetooth.h), as they are: commands, events, the
 * configuration file and the three bytes changed in it, the firmware names, the DFS table's arithmetic, the stages.
 * With BT_FW_DIR set to a directory holding the phone's own crnv21.bin and crbtfw21.tlv (pulled read-only from its /vendor/bt_firmware/image;
 * firmware/davinci/fw/, git-ignored) the "real_files" scenario reads them -- what TLV types, sections, tags and segments they hold -- and says it
 * in its output (BT_LOG=1); without it that scenario says so and passes.
 *
 *   bluetooth_test SCENARIO      (no argument: the list of scenarios)
 */
#include <stdlib.h>
#include <stdio.h>
#include "fakekernel.h"
#include <sys/board/bluetooth.h>
#include "board/bt_qca.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void
put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* A configuration file of the shape crnv21.bin has: the type 4 header word, a type 2 section of records (tags 2, 17, 27 and
 * another), a type 3 section after it. Returns its size. */
static uint32_t
make_nvm(uint8_t *f, bool container)
{
	uint8_t *p = f + (container ? 8 : 4), *records = p;
	static const struct { unsigned tag; unsigned length; uint8_t data[9]; } r[] = {
		{ 2, 6, { 0x00, 0x07, 0x64, 0x21, 0x90, 0x39 } },
		{ 17, 9, { 0x82, 0x01, 0x11, 0x08, 0x04, 0x0a, 0x28, 0x02, 0x15 } },
		{ 27, 1, { 0x01 } },
		{ 32, 2, { 0x04, 0x74 } },
	};
	uint32_t body, total;

	for (unsigned i = 0; i < 4; i++) {
		put16(p, r[i].tag);
		put16(p + 2, r[i].length);
		memset(p + 4, 0, 8);
		memcpy(p + 12, r[i].data, r[i].length);
		p += 12 + r[i].length;
	}
	body = (uint32_t)(p - records);
	if (container) {
		uint32_t word = 2u | body << 8;

		memcpy(f + 4, &word, 4);                /* (host order is little endian here and on the phone) */
		/* the second section, type 3, 20 bytes */
		word = 3u | 20u << 8;
		memcpy(p, &word, 4);
		memset(p + 4, 0x5a, 20);
		p += 24;
		total = (uint32_t)(p - f);
		word = 4u | (total - 4) << 8;
		memcpy(f, &word, 4);
	} else {
		uint32_t word = 2u | body << 8;

		memcpy(f, &word, 4);
		total = (uint32_t)(p - f);
	}
	return total;
}

static uint8_t nvm[1024];

/* ---- scenarios ---------------------------------------------------------------------------------- */

static void
steps(void)
{
	CHECK(btw_steps(0) == 0 && btw_steps(5) == 0 && btw_steps(-2) == 0 && btw_steps(100) == 0, "not a level: nothing");
	CHECK(btw_steps(-1) == BTW_LOOK, "level -1 only looks");
	CHECK(!(btw_steps(-1) & (BTW_CLOCKS | BTW_POWER)), "looking powers nothing");
	CHECK(btw_steps(1) == (BTW_LOOK | BTW_CLOCKS), "level 1: clocks, no power");
	CHECK((btw_steps(2) & BTW_POWER) && (btw_steps(2) & BTW_UART) && !(btw_steps(2) & BTW_FIRMWARE), "level 2: power and UART");
	CHECK((btw_steps(3) & BTW_FIRMWARE) && (btw_steps(3) & BTW_ADDRESS), "level 3: firmware and address");
	CHECK(btw_steps(4) == (btw_steps(3) | BTW_HANDOVER) && !(btw_steps(3) & BTW_HANDOVER), "level 4: all of level 3, and the handover (which 3 never does)");
	CHECK(btw_scan_seconds(-5) == 0 && btw_scan_seconds(0) == 0 && btw_scan_seconds(7) == 7 && btw_scan_seconds(30) == 30 &&
	    btw_scan_seconds(31) == 30 && btw_scan_seconds(0x7fffffff) == BTW_SCAN_MOST, "scan seconds bounded");
}

static void
commands(void)
{
	uint8_t out[32];
	uint8_t display[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	unsigned n;

	n = btw_command(out, sizeof(out), BTW_OP_RESET, NULL, 0);
	CHECK(n == 4 && !memcmp(out, "\x01\x03\x0c\x00", 4), "HCI_Reset: 01 03 0c 00");
	CHECK(btw_command(out, 3, BTW_OP_RESET, NULL, 0) == 0, "no room for a header: nothing");
	CHECK(btw_command(out, 5, 0x1234, (const uint8_t[]){ 1, 2 }, 2) == 0, "no room for the parameters: nothing");
	CHECK(btw_command(out, sizeof(out), 0x1234, out, 256) == 0, "more than 255 parameters: nothing");
	n = btw_write_address(out, sizeof(out), display);
	CHECK(n == 10 && !memcmp(out, "\x01\x14\xfc\x06\x02\x11\x22\x33\x44\x55", 10), "write address: 01 14 fc 06, high byte first (Linux's baswap)");
	CHECK(btw_write_address(out, 9, display) == 0, "address command with no room: nothing");
	n = btw_le_scan_params(out, sizeof(out));
	CHECK(n == 11 && out[1] == 0x0b && out[2] == 0x20 && out[3] == 7 && out[4] == 1, "LE scan params: active");
	n = btw_le_scan_enable(out, sizeof(out), true);
	CHECK(n == 6 && out[1] == 0x0c && out[2] == 0x20 && out[4] == 1, "LE scan enable on");
	n = btw_le_scan_enable(out, sizeof(out), false);
	CHECK(n == 6 && out[4] == 0, "LE scan enable off");
	n = btw_event_mask(out, sizeof(out));
	CHECK(n == 12 && out[1] == 0x01 && out[2] == 0x0c && out[3] == 8, "event mask command");
	CHECK((out[4 + 7] & 0x20) && (out[4 + 5] & 0x40) && (out[4] & 1), "mask: LE meta (bit 61), extended inquiry (bit 46), the default's bit 0");
	CHECK(!(out[4 + 7] & 0xc0), "mask: the reserved top bits left alone");
	n = btw_inquiry(out, sizeof(out), 8);
	CHECK(n == 9 && !memcmp(out, "\x01\x01\x04\x05\x33\x8b\x9e\x08\x00", 9), "inquiry: GIAC, length 8, no limit");
}

static void
addresses(void)
{
	uint8_t a[6] = { 0x02, 1, 2, 3, 4, 5 }, w[6];
	char text[24];

	CHECK(btw_address_usable(a), "an ordinary address");
	a[0] = 0x03;
	CHECK(!btw_address_usable(a), "a group address (first byte's low bit)");
	memset(a, 0, 6);
	CHECK(!btw_address_usable(a), "all zeros");
	memset(a, 0xff, 6);
	CHECK(!btw_address_usable(a), "all ones");
	a[0] = 0xaa;
	a[5] = 0x01;
	btw_wire_address(w, a);
	CHECK(w[0] == 0x01 && w[5] == 0xaa, "wire order is reversed");
	btw_address_text(text, sizeof(text), a);
	CHECK(!strcmp(text, "aa:ff:ff:ff:ff:01"), "text: %s", text);
	volatile unsigned room = 8;

	btw_address_text(text, room, a);
	CHECK(strlen(text) == 7, "text bounded by its room");
}

static void
answers(void)
{
	struct btw_answer a;
	static const uint8_t reset[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };
	static const uint8_t status[] = { 4, 0x0f, 4, 0, 1, 1, 4 };
	static const uint8_t bad_status[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0x12 };
	static const uint8_t addr[] = { 4, 0x0e, 10, 1, 9, 0x10, 0, 1, 2, 3, 4, 5, 6 };
	static const uint8_t cut[] = { 4, 0x0e, 10, 1, 9, 0x10, 0, 1 };

	CHECK(btw_answer_parse(reset, sizeof(reset), &a) && a.opcode == 0x0c03 && a.status == 0 && a.complete && a.count == 0, "reset's answer");
	CHECK(btw_answer_parse(bad_status, sizeof(bad_status), &a) && a.status == 0x12, "a refusal's status");
	CHECK(btw_answer_parse(status, sizeof(status), &a) && a.opcode == 0x0401 && !a.complete && a.status == 0, "a command status");
	CHECK(btw_answer_parse(addr, sizeof(addr), &a) && a.opcode == 0x1009 && a.count == 6 && a.params[5] == 6, "return parameters");
	CHECK(!btw_answer_parse(cut, sizeof(cut), &a), "a packet shorter than it says is none");
	CHECK(!btw_answer_parse(reset, 2, &a), "too short for a header");
}

static void
versions(void)
{
	struct btw_version v;
	static const uint8_t vendor[] = { 4, 0xff, 14, 0, 2, 0x0a, 0, 0, 0, 0x02, 0, 0x01, 0x02, 0x01, 0x02, 0, 0 };
	static const uint8_t complete[] = { 4, 0x0e, 16, 1, 0, 0xfc, 0, 0x0a, 0, 0, 0, 0x02, 0, 0x01, 0x02, 0x01, 0x02, 0, 0 };

	CHECK(btw_version_parse(vendor, sizeof(vendor), &v) == 1 && v.product == 0xa && v.patch == 2 && v.rom == 0x201 && v.soc_id == 0x201,
	    "a vendor event's version: %#x %#x %#x %#x", v.product, v.patch, v.rom, v.soc_id);
	CHECK(btw_version_parse(complete, sizeof(complete), &v) == 1 && v.soc_id == 0x201, "a command complete's version");
	{
		/* Linux's edl_hst_event_hdr after the opcode: status, sub-code 0x19, length 12, then the twelve bytes */
		static const uint8_t hst[] = { 4, 0x0e, 18, 1, 0, 0xfc, 0, 0x19, 12, 0x0a, 0, 0, 0, 0x01, 0, 0x01, 0x02, 0x40, 0x01, 0x02, 0x40 };

		CHECK(btw_version_parse(hst, sizeof(hst), &v) == 1 && v.product == 0xa && v.patch == 1 && v.rom == 0x201 && v.soc_id == 0x40020140,
		    "a command complete with the sub-code header: %#x %#x %#x %#x", v.product, v.patch, v.rom, v.soc_id);
	}
	CHECK(btw_version_parse(vendor, 9, &v) == -1, "a version too short");
	CHECK(btw_version_parse((const uint8_t[]){ 4, 0x0e, 4, 1, 3, 0x0c, 0 }, 7, &v) == 0, "the reset's answer is not a version");
	CHECK(btw_rom_number(0x201) == 0x21 && btw_rom_number(0x302) == 0x32 && btw_rom_number(0x00000201) == 0x21 &&
	    btw_rom_number(0xffffff0f) == 0xff, "the number in the file names");
	{
		char p[16], n[16];

		btw_firmware_names(0x201, p, n, sizeof(p));
		CHECK(!strcmp(p, "crbtfw21.tlv") && !strcmp(n, "crnv21.bin"), "names: %s %s", p, n);
		btw_firmware_names(0x302, p, n, sizeof(p));
		CHECK(!strcmp(p, "crbtfw32.tlv") && !strcmp(n, "crnv32.bin"), "names: %s %s", p, n);
		volatile unsigned room = 5;

		btw_firmware_names(0x201, p, n, room);
		CHECK(strlen(p) == 4 && strlen(n) == 4, "names bounded by their room");
	}
}

/* the answers to a TLV segment: Linux's vendor event (rtype 0x04: 04 ff 03 00 04 00), the same with the request's own 0x1e, a Command Complete with its sub-code */
static void
segment_answers(void)
{
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x04, 0x00 }, 6) == 1, "Linux's vendor event: taken");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x04, 0x05 }, 6) == -1, "Linux's vendor event, an error result");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x1e, 0x00 }, 6) == 1, "the vendor event with the request's own sub-code");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x00, 0x02, 0x00 }, 6) == 0, "a vendor event of another response (the version's 0x02)");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 3, 0x01, 0x04, 0x00 }, 6) == 0, "a vendor event whose cresp is not 0");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0xff, 2, 0x00, 0x04 }, 5) == 0, "one without a result");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x00, 0x1e }, 8) == 1, "a Command Complete with the sub-code 0x1e");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x0c, 0x1e }, 8) == -1, "a Command Complete refused");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0x0e, 5, 1, 0x00, 0xfc, 0x00, 0x19 }, 8) == 0, "a Command Complete of the version's request is not a segment's");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x00, 0xfc, 0x00 }, 7) == 1, "a bare Command Complete of 0xfc00");
	CHECK(btw_segment_answer((const uint8_t[]){ 4, 0x0e, 4, 1, 0x03, 0x0c, 0x00 }, 7) == 0, "HCI_Reset's Command Complete is none");
}

static void
nvm_shape(void)
{
	for (int container = 0; container < 2; container++) {
		uint32_t size = make_nvm(nvm, container);
		struct btw_nvm n = btw_nvm_scan(nvm, size);

		CHECK(n.ok && n.type == (container ? 4 : 2), "file type %u", n.type);
		CHECK(n.records == 4, "four records, got %u", n.records);
		CHECK(n.address >= 0 && !memcmp(nvm + n.address, "\x00\x07\x64\x21\x90\x39", 6), "tag 2's data found");
		CHECK(n.transport >= 0 && !memcmp(nvm + n.transport, "\x82\x01\x11", 3), "tag 17's data found");
		CHECK(n.sleep >= 0 && nvm[n.sleep] == 1, "tag 27's data found");
		{
			struct btw_section sec[4];
			unsigned count = btw_nvm_sections(nvm, size, sec, 4);

			CHECK(container ? count == 2 && sec[0].type == 2 && sec[1].type == 3 && sec[1].body == 20 && sec[0].at == 8 : count == 0, "the sections: %u", count);
		}
	}
	CHECK(!btw_nvm_scan(NULL, 100).ok && !btw_nvm_scan(nvm, 8).ok, "no file, a short file");
	{
		uint32_t size = make_nvm(nvm, true);

		nvm[1] = 0xff;
		nvm[2] = 0xff;                          /* a header that says more than there is */
		CHECK(!btw_nvm_scan(nvm, size).ok, "a header longer than the file: not a file");
	}
}

static void
nvm_bounds(void)
{
	/* a record that runs past its section ends the walk with what was found before it kept; offsets are never past the file */
	uint32_t size = make_nvm(nvm, false);
	struct btw_nvm n;

	put16(nvm + 4 + 12 + 6 + 2, 0xffff);       /* tag 17's length: far past the section */
	n = btw_nvm_scan(nvm, size);
	CHECK(n.ok && n.address >= 0 && n.transport < 0 && n.sleep < 0, "a record too long: the walk stops there");
	/* a tag 17 that is too short to hold three bytes */
	size = make_nvm(nvm, false);
	put16(nvm + 4 + 12 + 6 + 2, 2);
	n = btw_nvm_scan(nvm, size);
	CHECK(n.transport < 0, "a tag 17 of two bytes is not read");
	/* a patch against offsets handed in by a caller that is wrong: nothing written past the buffer */
	{
		uint8_t small[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
		struct btw_nvm bad = { true, 4, 0, 6, 6, 7 };
		struct btw_patched p = btw_nvm_patch(small, sizeof(small), &bad, BTW_NVM_FIRST_RUN, BTW_BAUD_115200);

		CHECK(!p.transport && p.sleep && small[7] == 0 && small[6] == 7, "offsets past the buffer: tag 17 not touched, 27 at its last byte");
		bad.sleep = 8;
		p = btw_nvm_patch(small, sizeof(small), &bad, BTW_NVM_FIRST_RUN, BTW_BAUD_115200);
		CHECK(!p.sleep, "an offset at the end: not touched");
	}
	/* a file of nothing but records of length 0 is walked a bounded number of times */
	{
		static uint8_t big[8 + 12 * 4000];
		uint32_t word = 2u | ((12 * 4000) << 8);

		memcpy(big, &word, 4);
		memset(big + 4, 0, sizeof(big) - 4);
		n = btw_nvm_scan(big, 4 + 12 * 4000);
		CHECK(n.ok && n.records == BTW_NVM_RECORDS_MOST, "the walk is bounded: %u records", n.records);
	}
}

static void
nvm_patch(void)
{
	uint32_t size = make_nvm(nvm, true);
	static uint8_t copy[1024];
	struct btw_nvm n = btw_nvm_scan(nvm, size);
	struct btw_patched p;

	memcpy(copy, nvm, size);
	p = btw_nvm_patch(copy, size, &n, BTW_NVM_FIRST_RUN, BTW_BAUD_115200);
	CHECK(p.transport && !memcmp(p.transport_before, "\x82\x01\x11", 3) && !memcmp(p.transport_after, "\x02\x01\x00", 3),
	    "first run: tag 17 82 01 11 -> 02 01 00: %02x %02x %02x", p.transport_after[0], p.transport_after[1], p.transport_after[2]);
	CHECK(p.sleep && p.sleep_before == 1 && p.sleep_after == 0, "in-band sleep off");
	for (uint32_t i = 0; i < size; i++) {
		bool ours = (int32_t)i == n.transport || (int32_t)i == n.transport + 2 || (int32_t)i == n.sleep;

		CHECK(ours || copy[i] == nvm[i], "byte %u changed that is not one of the three", i);
	}
	CHECK(!memcmp(nvm + n.transport + 3, copy + n.transport + 3, 6), "the rest of tag 17 untouched");
	memcpy(copy, nvm, size);
	p = btw_nvm_patch(copy, size, &n, BTW_NVM_STOCK, BTW_BAUD_115200);
	CHECK(!memcmp(copy, nvm, size) && !memcmp(p.transport_after, "\x82\x01\x11", 3) && p.sleep_after == 1, "stock: nothing changed");
	memcpy(copy, nvm, size);
	p = btw_nvm_patch(copy, size, &n, BTW_NVM_KEEP_FLOW, BTW_BAUD_115200);
	CHECK(copy[n.transport] == 0x82 && copy[n.transport + 2] == 0 && copy[n.sleep] == 0, "keep-flow: baud and sleep, not the flag");
	/* the original file's own memory is not the patched one's: the test patched a copy, the original still has what it had */
	CHECK(nvm[n.transport + 2] == 0x11 && nvm[n.sleep] == 1, "the original is as it was");
}

static void
header_words(void)
{
	/* the real files' header words (crnv21.bin, crbtfw21.tlv) */
	uint8_t nv[16] = { 0x04, 0xe7, 0x11, 0x00 };
	uint8_t tlv[64] = { 0x01, 0xa0, 0xb3, 0x02, 0xa0, 0xb2, 0x02, 0x00, 0x88, 0xb2, 0x02, 0x00, 0x01, 0x02, 0x03, 0x00, 0x0a, 0x00,
	    0x01, 0x02, 0x02, 0x00, 0x00, 0x80 };
	struct bt_qca_file f;

	CHECK(btw_le32(nv) == 0x0011e704u, "word %#x", btw_le32(nv));
	/* the NVM, whose header type is 4: bt_qca_identify() does not take it as a configuration; this driver does not ask it to */
	f = bt_qca_identify(nv, 4 + 0x11e7);
	CHECK(f.kind == BT_QCA_NOT_ONE, "bt_qca.h knows types 1 and 2 only: a type 4 file is none of them (this driver reads it with btw_nvm_scan)");
	/* the patch: its header parses with the existing code (the first word 0x02b3a001 of crbtfw21.tlv) */
	CHECK(btw_le32(tlv) == 0x02b3a001u, "word %#x", btw_le32(tlv));
	{
		uint8_t file[0x2b3a0 + 8];

		memset(file, 0, sizeof(file));
		memcpy(file, tlv, 24);
		f = bt_qca_identify(file, 0x2b3a0 + 4);
		CHECK(f.kind == BT_QCA_PATCH && f.product == 0xa && f.rom_build == 0x201 && f.patch_version == 2 && f.mode == BT_QCA_NO_EITHER,
		    "patch header: kind %d product %#x rom %#x patch %#x mode %u", f.kind, f.product, f.rom_build, f.patch_version, f.mode);
	}
}

static void
hearing(void)
{
	struct btw_heard h[4];
	uint8_t two[64];
	unsigned n;
	/* LE advertising report: one report, ADV_IND, address 11:22:33:44:55:66 (on the wire 66 55 ... 11), data: flags and the name "Hi" */
	/* 7 bytes of data: 02 01 06 03 09 'H' 'i' */
	{
		uint8_t fixed[] = { 4, 0x3e, 0, 2, 1, 0, 1, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 7, 2, 1, 6, 3, 9, 'H', 'i', 0xc4 };

		fixed[2] = (uint8_t)(sizeof(fixed) - 3);
		n = btw_le_reports(fixed, sizeof(fixed), h, 4);
		CHECK(n == 1 && h[0].address[0] == 0x11 && h[0].address[5] == 0x66 && h[0].rssi == (int8_t)0xc4 && !strcmp((char *)h[0].name, "Hi"),
		    "one report: %u, name '%s', rssi %d", n, h[0].name, h[0].rssi);
		CHECK(btw_le_reports(fixed, sizeof(fixed) - 3, h, 4) == 0, "cut short: none");
		fixed[4] = 2;
		CHECK(btw_le_reports(fixed, sizeof(fixed), h, 4) == 1, "a count of two with room for one: one");
		fixed[4] = 0;
		CHECK(btw_le_reports(fixed, sizeof(fixed), h, 4) == 0, "a count of zero: none");
	}
	/* two reports, the second malformed (its data length past the end) */
	memcpy(two, "\x04\x3e\x00\x02\x02", 5);
	{
		unsigned at = 5;
		static const uint8_t rep1[] = { 0, 1, 1, 2, 3, 4, 5, 6, 0, 0xb0 };

		memcpy(two + at, rep1, sizeof(rep1));
		at += sizeof(rep1);
		static const uint8_t rep2[] = { 0, 1, 1, 2, 3, 4, 5, 6, 40, 0xb0 };

		memcpy(two + at, rep2, sizeof(rep2));
		at += sizeof(rep2);
		two[2] = (uint8_t)(at - 3);
		n = btw_le_reports(two, at, h, 4);
		CHECK(n == 1, "the malformed one ends the list: %u", n);
	}
	/* inquiry result with RSSI (0x22), two responses: addresses first, then the other fields by kind */
	{
		uint8_t q[4 + 2 * 14] = { 4, 0x22, 2 * 14 + 1, 2 };
		unsigned at = 4;

		for (unsigned k = 0; k < 2; k++) {
			for (unsigned i = 0; i < 6; i++) {
				q[at++] = (uint8_t)(0x10 * (k + 1) + i);
			}
		}
		memset(q + at, 1, 2 + 2 * 3 + 2 * 2 + 0);      /* psrm, reserved, cod, clock offset: not read */
		at += 2 * 1 + 2 * 1 + 2 * 3 + 2 * 2;
		q[at++] = (uint8_t)-60;
		q[at++] = (uint8_t)-70;
		CHECK(at == sizeof(q), "built %u of %u", at, (unsigned)sizeof(q));
		n = btw_inquiry_results(q, sizeof(q), h, 4);
		CHECK(n == 2 && h[0].rssi == -60 && h[1].rssi == -70 && h[0].address[5] == 0x10 && h[1].address[0] == 0x25, "two results with RSSI");
		CHECK(btw_inquiry_results(q, sizeof(q) - 1, h, 4) == 0, "cut short: none");
		q[1] = 0x02;
		n = btw_inquiry_results(q, sizeof(q), h, 4);
		CHECK(n == 2 && h[0].rssi == 127, "without RSSI: none given");
		CHECK(btw_inquiry_results(q, sizeof(q), h, 1) == 1, "room for one");
	}
	/* the extended result (0x2f) */
	{
		uint8_t x[4 + 14 + 8] = { 4, 0x2f, 0, 1, 1, 2, 3, 4, 5, 6, 1, 0, 0, 0, 0, 0, 0, (uint8_t)-55, 5, 9, 'A', 'B', 'C', 'D' };

		x[2] = (uint8_t)(sizeof(x) - 3);
		n = btw_inquiry_results(x, sizeof(x), h, 2);
		CHECK(n == 1 && h[0].rssi == -55 && h[0].address[0] == 6 && !strcmp((char *)h[0].name, "ABCD"), "extended: %u '%s'", n, h[0].name);
	}
	CHECK(btw_inquiry_results((const uint8_t[]){ 4, 0x05, 1, 0 }, 4, h, 2) == 0, "another event: none");
	/* the name is printable: a control character is a question mark; a name too long for its room is cut */
	{
		uint8_t name[4];
		const uint8_t data[] = { 6, 9, 'a', 1, 'c', 'd', 'e' };

		btw_ad_name(data, sizeof(data), name, sizeof(name));
		CHECK(!strcmp((char *)name, "a?c"), "name '%s'", name);
		btw_ad_name((const uint8_t[]){ 9, 8, 'x' }, 3, name, sizeof(name));
		CHECK(name[0] == 0, "a field longer than the data: no name");
	}
}

static void
dfs(void)
{
	/* Linux's F(7372800, GPLL0_OUT_EVEN, 1, 384, 15625): cfg = hid 1, source 6, mode 2; m 384, n register ~(15625 - 384) */
	uint32_t cfg = 1 | (6 << 8) | (2 << 12), m = 384, n = (~(15625u - 384)) & 0xffff;
	uint32_t cfgs[8] = { 0 }, ms[8] = { 0 }, ns[8] = { 0 };

	CHECK(btw_rcg_hz(cfg, m, n) == 7372800, "the table's 7.3728 MHz: %u", btw_rcg_hz(cfg, m, n));
	CHECK(btw_rcg_hz(0 | (0 << 8), 0, 0) == 19200000, "crystal, undivided");
	CHECK(btw_rcg_hz((6 << 8) | 3, 0, 0) == 150000000, "GPLL0 even, divided by two (half-integer hid 3)");
	CHECK(btw_rcg_hz((3 << 8), 0, 0) == 0, "an unknown source: 0");
	CHECK(btw_dfs_enabled(1) && !btw_dfs_enabled(0) && !btw_dfs_enabled(0xfffffffe), "DFS on: bit 0");
	for (int i = 0; i < 8; i++) {
		cfgs[i] = 0;
	}
	CHECK(btw_dfs_find(cfgs, ms, ns, 7372800) == -1, "a table of crystals: not found");
	cfgs[5] = cfg;
	ms[5] = m;
	ns[5] = n;
	CHECK(btw_dfs_find(cfgs, ms, ns, 7372800) == 5, "level 5 found");
	CHECK(btw_dfs_find(cfgs, ms, ns, 14745600) == -1, "another rate: not found");
	/* the registers: where they are */
	CHECK(BTW_DFS_CFG(0) == 0x1c && BTW_DFS_M(0) == 0x5c && BTW_DFS_N(0) == 0x9c && BTW_DFS_CFG(7) == 0x38, "register offsets");
}

/* The phone's own files (firmware/davinci/fw, git-ignored): what the TLV parser makes of them, said (BT_LOG=1) and checked against what was read off them:
 * crbtfw21.tlv is a type 1 patch of 229852 bytes (a 256-byte signature after the 229592 its header counts), download mode 3 (only the last segment answered),
 * 946 segments of 243; crnv21.bin a type 4 container of a type 2 section of 46 records (tags 2, 17, 27 among them) and a type 3 section of more. */
static void
real_files(void)
{
	const char *dir = getenv("BT_FW_DIR");
	char path[512];
	static uint8_t file[300000];
	bool say = getenv("BT_LOG") != NULL;

	if (dir == NULL) {
		fprintf(stderr, "(BT_FW_DIR not set: the real files are not read)\n");
		return;
	}
	snprintf(path, sizeof(path), "%s/crnv21.bin", dir);
	FILE *f = fopen(path, "rb");

	if (f == NULL) {
		fprintf(stderr, "(no %s)\n", path);
		return;
	}
	size_t size = fread(file, 1, sizeof(file), f);

	fclose(f);
	CHECK(size == 4710, "crnv21.bin is 4710 bytes: %zu", size);
	struct btw_nvm n = btw_nvm_scan(file, (uint32_t)size);

	CHECK(n.ok && n.type == 4, "crnv21.bin: a type 4 file");
	CHECK(n.records == 46, "records walked (the type 2 section's): %u", n.records);
	CHECK(n.address == 20 && !memcmp(file + n.address, "\x00\x07\x74\x21\x90\x39", 6), "tag 2 at 20");
	CHECK(n.transport == 55 && !memcmp(file + n.transport, "\x82\x01\x11", 3), "tag 17 at 55: %d", n.transport);
	CHECK(n.sleep == 145 && file[n.sleep] == 1, "tag 27 at 145: %d", n.sleep);
	{
		struct btw_section sec[4];
		unsigned count = btw_nvm_sections(file, (uint32_t)size, sec, 4);

		CHECK(count == 2 && sec[0].type == 2 && sec[0].at == 8 && sec[0].body == 3627 && sec[1].type == 3 && sec[1].at == 3639 && sec[1].body == 1071,
		    "two sections, type 2 (3627 bytes at 8) and type 3 (1071 at 3639): %u", count);
		if (say) {
			printf("crnv21.bin: header type %u, length %u of %u; %u sections:", file[0], btw_le32(file) >> 8, (unsigned)size, count);
			for (unsigned i = 0; i < count && i < 4; i++) {
				printf(" [type %u, %u bytes at %u]", sec[i].type, sec[i].body, sec[i].at);
			}
			printf("\n");
		}
		/* the tags of the type 2 section, as Linux's loop would see them if it started at the section's records */
		if (say) {
			printf("crnv21.bin: type 2 section tags:");
			for (uint32_t at = sec[0].at; at + 12 <= sec[0].at + sec[0].body;) {
				unsigned tag = file[at] | file[at + 1] << 8, len = file[at + 2] | file[at + 3] << 8;

				printf(" %u(%u)", tag, len);
				at += 12 + len;
			}
			printf("\n");
		}
	}
	{
		static uint8_t copy[8192];
		struct btw_patched p;

		memcpy(copy, file, size);
		p = btw_nvm_patch(copy, (uint32_t)size, &n, BTW_NVM_FIRST_RUN, BTW_BAUD_115200);
		CHECK(copy[55] == 0x02 && copy[56] == 0x01 && copy[57] == 0 && copy[145] == 0 && p.transport && p.sleep, "patched: tag 17 82 01 11 -> 02 01 00, tag 27 01 -> 00");
		unsigned changed = 0;

		for (size_t i = 0; i < size; i++) {
			changed += copy[i] != file[i];
		}
		CHECK(changed == 3, "exactly three bytes changed: %u", changed);
		memcpy(copy, file, size);
		(void)btw_nvm_patch(copy, (uint32_t)size, &n, BTW_NVM_KEEP_FLOW, BTW_BAUD_115200);
		CHECK(copy[55] == 0x82 && copy[57] == 0 && copy[145] == 0, "the flow-control bit kept in the other mode");
		/* what goes out: the three bytes are in segment 0 of the 20 (243 bytes of the file after the six of the command), at 6 + their offsets, as the driver sends the copy */
		memcpy(copy, file, size);
		(void)btw_nvm_patch(copy, (uint32_t)size, &n, BTW_NVM_FIRST_RUN, BTW_BAUD_115200);
		{
			static uint8_t cmd[BT_QCA_COMMAND_MOST], stock_cmd[BT_QCA_COMMAND_MOST];
			unsigned len = bt_qca_segment(cmd, sizeof(cmd), copy, (uint32_t)size, 0), stock_len = bt_qca_segment(stock_cmd, sizeof(stock_cmd), file, (uint32_t)size, 0);

			CHECK(bt_qca_segments((uint32_t)size) == 20 && len == 6 + 243 && stock_len == len, "the configuration is 20 segments, the first of 243 bytes: %u", len);
			CHECK(cmd[6 + 55] == 0x02 && cmd[6 + 56] == 0x01 && cmd[6 + 57] == 0x00 && cmd[6 + 145] == 0x00 && stock_cmd[6 + 55] == 0x82 && stock_cmd[6 + 57] == 0x11 && stock_cmd[6 + 145] == 0x01,
			    "the edited bytes are in segment 0 as sent: tag 17 %02x %02x %02x (was %02x %02x %02x), tag 27 %02x (was %02x)", cmd[6 + 55], cmd[6 + 56], cmd[6 + 57], stock_cmd[6 + 55],
			    stock_cmd[6 + 56], stock_cmd[6 + 57], cmd[6 + 145], stock_cmd[6 + 145]);
			if (say) {
				printf("segment 0 of crnv21.bin as sent (the command's 6 bytes, then file bytes 0..242): %02x %02x %02x %02x %02x %02x | tag 17 at file 55: %02x %02x %02x %02x %02x %02x %02x %02x %02x"
				    " | tag 27 at 145: %02x\n", cmd[0], cmd[1], cmd[2], cmd[3], cmd[4], cmd[5], cmd[6 + 55], cmd[6 + 56], cmd[6 + 57], cmd[6 + 58], cmd[6 + 59], cmd[6 + 60], cmd[6 + 61],
				    cmd[6 + 62], cmd[6 + 63], cmd[6 + 145]);
			}
		}
		/* a patch for 230400 and for 3.2 Mbaud asks for those codes (5 and 0x11), the third byte only */
		memcpy(copy, file, size);
		(void)btw_nvm_patch(copy, (uint32_t)size, &n, BTW_NVM_FIRST_RUN, (uint8_t)btw_baud_code(230400));
		CHECK(copy[57] == 5 && btw_nvm_baud_code(file, (uint32_t)size, &n) == 0x11 && btw_baud_of_code(0x11) == 3200000, "the file asks for 3.2 Mbaud; a patch for 230400 writes 5");
	}
	snprintf(path, sizeof(path), "%s/crbtfw21.tlv", dir);
	f = fopen(path, "rb");
	CHECK(f != NULL, "crbtfw21.tlv present");
	if (f != NULL) {
		size = fread(file, 1, sizeof(file), f);
		fclose(f);
		CHECK(size == 229852, "crbtfw21.tlv is 229852 bytes: %zu", size);
		struct bt_qca_file q = bt_qca_identify(file, (uint32_t)size);

		CHECK(q.kind == BT_QCA_PATCH && q.rom_build == 0x201 && q.mode == BT_QCA_NO_EITHER && q.product == 0xa && q.patch_version == 2,
		    "the real patch: kind %d rom %#x mode %u product %#x patch %#x", q.kind, q.rom_build, q.mode, q.product, q.patch_version);
		CHECK(bt_qca_segments((uint32_t)size) == 946 && size % 243 == 217, "segments: %u, the last of %zu bytes", bt_qca_segments((uint32_t)size), size % 243);
		/* the header as Linux's struct tlv_type_patch: total size, data length, format, signature, mode, product, ROM build, patch, entry */
		CHECK(bt_qca_le32(file + 4) == 229592 && bt_qca_le32(file + 8) == 229568 && bt_qca_le32(file + 8) + 24 == bt_qca_le32(file + 4) && file[12] == 1 && file[13] == 2 &&
		    bt_qca_le32(file + 24) == 0x209e4, "the header's sizes agree (data + 24 = total) and the file carries %u more bytes after the total (the signature)",
		    (unsigned)(size - 4 - bt_qca_le32(file + 4)));
		CHECK(size - 4 - bt_qca_le32(file + 4) == 256, "a 256-byte trailer");
		/* the answers asked for: mode 3, only the last of 946 */
		unsigned asked = 0;

		for (uint32_t i = 0; i < 946; i++) {
			asked += bt_qca_answered(q.mode, (uint32_t)size, i);
		}
		CHECK(asked == 1 && bt_qca_answered(q.mode, (uint32_t)size, 945), "only the last of the 946 segments is answered in mode 3: %u", asked);
		/* every segment is a 0xfc00 command of sub-command 0x1e, at most 243 bytes of the file; together they are the whole file */
		{
			static uint8_t cmd[BT_QCA_COMMAND_MOST];
			static uint8_t back[300000];
			size_t at = 0;

			for (uint32_t i = 0; i < 946; i++) {
				unsigned len = bt_qca_segment(cmd, sizeof(cmd), file, (uint32_t)size, i);

				if (len < 7 || cmd[0] != 1 || cmd[1] != 0 || cmd[2] != 0xfc || cmd[4] != 0x1e || cmd[3] != cmd[5] + 2u || len != 6u + cmd[5] || cmd[5] > 243) {
					CHECK(false, "segment %u is a command of 0xfc00", i);
					break;
				}
				memcpy(back + at, cmd + 6, cmd[5]);
				at += cmd[5];
			}
			CHECK(at == size && !memcmp(back, file, size), "the 946 segments carry the whole file: %zu of %zu", at, size);
		}
		if (say) {
			printf("crbtfw21.tlv: TLV type %u, length %u of %zu; patch header total %u data %u format %u signature %u mode %u product %#x ROM build %#x patch %#x "
			    "entry %#x; %u segments of 243 (last %zu), %zu bytes after the total; names by the ROM version 0x201: ", file[0], bt_qca_le32(file) >> 8, size,
			    bt_qca_le32(file + 4), bt_qca_le32(file + 8), file[12], file[13], q.mode, q.product, q.rom_build, q.patch_version, bt_qca_le32(file + 24),
			    bt_qca_segments((uint32_t)size), size % 243, size - 4 - bt_qca_le32(file + 4));
			{
				char p[16], nv[16];

				btw_firmware_names(0x201, p, nv, sizeof(p));
				printf("%s %s\n", p, nv);
			}
		}
	}
}

/* the serial engine's divider for a baud rate, and the pulse sequence's constants */
static void
uart_divider(void)
{
	/* the source the driver uses, 7.3728 MHz = 16 x 115200 x 4: 115200 and, exactly, the 2400 of the power pulses */
	CHECK(btw_uart_divider(7372800, 115200, 16) == 4 && btw_uart_divider(7372800, 115200, 32) == 2, "115200 baud: 4 (16x) or 2 (32x)");
	CHECK(btw_uart_divider(7372800, 2400, 16) == 192 && btw_uart_divider(7372800, 2400, 32) == 96, "2400 baud: 192 (16x) or 96 (32x)");
	CHECK(btw_uart_baud(7372800, 192, 16) == 2400 && btw_uart_baud(7372800, 96, 32) == 2400 && btw_uart_baud(7372800, 4, 16) == 115200,
	    "the rates the dividers give: exactly 2400 and 115200");
	/* the 19.2 MHz crystal: 2400 is exact (500, 250), 115200 is not (4 percent off at best) */
	CHECK(btw_uart_divider(19200000, 2400, 16) == 500 && btw_uart_divider(19200000, 2400, 32) == 250, "2400 baud from the crystal");
	CHECK(btw_uart_divider(19200000, 115200, 16) == 0 && btw_uart_divider(19200000, 115200, 32) == 0, "115200 from the crystal: not within 2 percent");
	/* the limits: 12 bits (4095), a source slower than the baud, nothing asked */
	CHECK(btw_uart_divider(7372800, 300, 16) == 1536, "300 baud: 1536");
	CHECK(btw_uart_divider(7372800, 50, 16) == 0, "50 baud would take 9216: more than 4095");
	CHECK(btw_uart_divider(7372800, 4000000, 16) == 0 && btw_uart_divider(7372800, 0, 16) == 0 && btw_uart_divider(0, 2400, 16) == 0 &&
	    btw_uart_divider(7372800, 2400, 0) == 0, "no divider for what cannot be made");
	CHECK(btw_uart_divider(BTW_DIV_MAX * 16u * 2400u, 2400, 16) == BTW_DIV_MAX, "the largest divider, 4095, is reachable");
	CHECK(btw_uart_divider((BTW_DIV_MAX + 2) * 16u * 2400u, 2400, 16) == 0, "4097 is not");
	CHECK(btw_uart_baud(7372800, 0, 16) == 0 && btw_uart_baud(7372800, 4, 0) == 0, "no rate from a zero divider");
	{
		/* the packing, Linux's se_get_packing_config(): a UART's (8, 4, false) and I2C/SPI's (8, 4, true), the latter the values geni_i2c.h and
		 * geni_spi.h write and that work on the phone; never the 0x7b8ee/0xfbeee (start 7 counting up) that shifted every byte by seven bits */
		uint32_t cfg[2];

		btw_geni_packing(8, 4, false, cfg);
		CHECK(cfg[0] == 0x4380e && cfg[1] == 0xc3e0e, "UART packing LSB first: %#x %#x", cfg[0], cfg[1]);
		CHECK(cfg[0] != 0x7b8ee && cfg[1] != 0xfbeee, "not the shifted packing");
		btw_geni_packing(8, 4, true, cfg);
		CHECK(cfg[0] == 0x7f8fe && cfg[1] == 0xffefe, "I2C/SPI packing MSB first: %#x %#x", cfg[0], cfg[1]);
		btw_geni_packing(8, 1, false, cfg);
		CHECK(cfg[0] == 0xf && cfg[1] == 0, "a console's one byte a word: %#x %#x", cfg[0], cfg[1]);
		btw_geni_packing(8, 5, false, cfg);
		CHECK(cfg[0] == 0 && cfg[1] == 0, "more than four vectors: none");
	}
	/* the pulses: the bytes, the baud rates, the waits of Linux's qca_regulator_init / qca_send_power_pulse */
	CHECK(BTW_PULSE_OFF == 0xc0 && BTW_PULSE_ON == 0xfc && BTW_BAUD_PULSE == 2400 && BTW_BAUD_INIT == 115200 && BTW_PULSE_BOOT_MS == 100,
	    "the pulse constants");
	CHECK(BTW_PULSE_OFF_SETTLE_MS >= 1 && BTW_PULSE_OFF_SETTLE_MS <= 10, "the OFF pulse's wait is within usleep_range(1000, 10000)");
	CHECK(!btw_pulse_default(-1) && !btw_pulse_default(0) && !btw_pulse_default(1) && btw_pulse_default(2) && btw_pulse_default(3),
	    "the pulses are the default from level 2, where the chip is powered");
}

/* the edges of BYTES sent as 8N1 at BAUD (idle high, LSB first, a start bit low, a stop bit high), the first start bit at START_NS; returns how many */
static unsigned
uart_edges(const uint8_t *bytes, unsigned count, unsigned baud, uint32_t start_ns, uint32_t *t)
{
	unsigned n = 0;
	bool level = true;

	for (unsigned i = 0; i < count; i++) {
		for (unsigned bit = 0; bit < 10; bit++) {
			bool v = bit == 0 ? false : bit == 9 ? true : ((bytes[i] >> (bit - 1)) & 1) != 0;

			if (v != level) {
				t[n++] = start_ns + (uint32_t)(((uint64_t)(i * 10 + bit) * 1000000000ull + baud / 2) / baud);
				level = v;
			}
		}
	}
	return n;
}

/* the baud probe's arithmetic: measured baud, pulse width to baud, the standard rate, the real oversampling, the line's edges, an RX word's bytes, GPLL0 */
static void
probe_math(void)
{
	static const uint8_t event[] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };         /* HCI_Reset's command complete */
	uint32_t t[128];

	/* 64 bytes at 115200 take 640 bits = 5555556 ns; at 2400, 266666667 ns */
	CHECK(btw_measured_baud(64, 5555556) == 115200 && btw_measured_baud(64, 266666667) == 2400, "64 bytes' time gives the rate: %u %u",
	    btw_measured_baud(64, 5555556), btw_measured_baud(64, 266666667));
	CHECK(btw_measured_baud(64, 11111111) == 57600, "twice the time is half the rate: %u", btw_measured_baud(64, 11111111));
	CHECK(btw_measured_baud(48, 4166667) == 115200, "the difference of a 64 and a 16 byte transfer: %u", btw_measured_baud(48, 4166667));
	CHECK(btw_measured_baud(64, 0) == 0 && btw_measured_baud(0, 100) == 0, "no time: no rate");
	/* a pulse of one bit */
	CHECK(btw_pulse_baud(8681) == 115194 && btw_pulse_baud(8680) == 115207 && btw_pulse_baud(416667) == 2400 && btw_pulse_baud(333) == 3003003 && btw_pulse_baud(0) == 0, "pulse width to rate: %u %u %u",
	    btw_pulse_baud(8681), btw_pulse_baud(416667), btw_pulse_baud(333));
	/* the standard rates, within 5 percent */
	CHECK(btw_standard_baud(115273) == 115200 && btw_standard_baud(57600) == 57600 && btw_standard_baud(120000) == 115200 && btw_standard_baud(230000) == 230400 &&
	    btw_standard_baud(3000000) == 3000000 && btw_standard_baud(3150000) == 3200000, "nearest standard rate");
	CHECK(btw_standard_baud(150000) == 0 && btw_standard_baud(0) == 0 && btw_standard_baud(1000) == 0 && btw_standard_baud(5000000) == 0, "none near 150000, 0, 1000, 5000000");
	CHECK(btw_standard_baud(109440) == 115200 && btw_standard_baud(109000) == 0, "the 5 percent edge: 109440 is, 109000 is not");
	/* the oversampling: a divider made for 16 that runs at half the rate is really 32; at the same rate, 16 */
	CHECK(btw_effective_sampling(16, 115200, 115200) == 16 && btw_effective_sampling(16, 115200, 57600) == 32 && btw_effective_sampling(16, 115200, 230400) == 8 &&
	    btw_effective_sampling(32, 115200, 115000) == 32 && btw_effective_sampling(16, 115200, 28800) == 64, "real oversampling from the measured rate");
	CHECK(btw_effective_sampling(16, 115200, 80000) == 0 && btw_effective_sampling(16, 0, 1) == 0 && btw_effective_sampling(0, 1, 1) == 0 &&
	    btw_effective_sampling(16, 115200, 0) == 0, "none for a rate that fits no oversampling, and for nothing");
	/* the line: the command complete at 115200 and at 460800 */
	for (unsigned k = 0; k < 2; k++) {
		unsigned baud = k ? 460800 : 115200, n = uart_edges(event, sizeof(event), baud, 1000000, t);
		uint32_t low = btw_narrowest_pulse(t, n, true, 0), any = btw_narrowest_pulse(t, n, true, -1), high = btw_narrowest_pulse(t, n, true, 1);
		uint32_t bit = (uint32_t)(1000000000ull / baud);

		CHECK(n > 10 && n < 40, "edges of seven bytes: %u", n);
		/* 0x01 and 0x03 start a bit low (start bit alone, then the 1 of bit 0): a one-bit low pulse exists */
		CHECK(low + 2 >= bit && low <= bit + 2, "baud %u: narrowest low pulse one bit (%u ns, bit %u ns)", baud, low, bit);
		CHECK(any == low || any <= low, "narrowest of either level <= the low one: %u %u", any, low);
		CHECK(high + 2 >= bit && high <= bit + 2, "baud %u: narrowest high pulse one bit too (%u)", baud, high);
		CHECK(btw_standard_baud(btw_pulse_baud(low)) == baud, "baud %u: the implied rate is the standard one: %u", baud, btw_pulse_baud(low));
		/* before the first edge the line is idle high, the first pulse low, and so on */
		CHECK(btw_level_at(t, n, true, 0) && btw_level_at(t, n, true, 999999) && !btw_level_at(t, n, true, 1000000) && !btw_level_at(t, n, true, 1000000 + bit - 5) &&
		    btw_level_at(t, n, true, t[1]), "levels around the start bit at %u", baud);
		CHECK(btw_level_at(t, n, true, 2000000000u) == true, "idle high after the last byte");
	}
	/* a first byte of 0x04 alone: start and two zero bits make a three-bit low pulse: the narrowest low there is 3 bits */
	{
		static const uint8_t one[] = { 0x04 };
		unsigned n = uart_edges(one, 1, 115200, 0, t);

		CHECK(btw_narrowest_pulse(t, n, true, 0) > 3 * 8681 - 5 && btw_narrowest_pulse(t, n, true, 0) < 3 * 8681 + 5, "0x04: a low of three bits: %u", btw_narrowest_pulse(t, n, true, 0));
		CHECK(btw_narrowest_pulse(t, n, true, 1) > 8681 - 5 && btw_narrowest_pulse(t, n, true, 1) < 8681 + 5, "0x04: its one high bit");
	}
	/* a pulse cut short by one late read (3 us of a 8.68 us bit): the narrowest is wrong, the width several pulses share is not */
	{
		unsigned n = uart_edges(event, sizeof(event), 115200, 1000000, t), spoiled = 0;
		uint32_t shared;

		for (unsigned i = 0; i + 1 < n; i++) {
			if (t[i + 1] - t[i] < 9000 && t[i + 1] - t[i] > 8000) {
				t[i + 1] -= 5500;               /* (and everything after it, as a shifted edge) */
				spoiled = i + 1;
				break;
			}
		}
		CHECK(spoiled != 0 && btw_narrowest_pulse(t, n, true, -1) < 4000, "the plain narrowest is fooled by a cut pulse: %u", btw_narrowest_pulse(t, n, true, -1));
		shared = btw_repeated_pulse(t, n, true, -1, 3);
		CHECK(shared > 8000 && shared < 9400, "the width 3 or more share is still the bit: %u", shared);
		CHECK(btw_standard_baud(btw_pulse_baud(shared)) == 115200, "and its rate the standard one");
		CHECK(btw_repeated_pulse(t, n, true, -1, 100) == 0 && btw_repeated_pulse(t, 0, true, -1, 3) == 0 && btw_repeated_pulse(t, n, true, 0, 3) > 8000,
		    "none when nothing is shared that often or there are no edges; the low pulses alone share it too");
	}
	CHECK(btw_narrowest_pulse(t, 0, true, 0) == 0 && btw_narrowest_pulse(t, 1, true, -1) == 0, "no complete pulse from no or one edge");
	CHECK(btw_level_at(t, 0, false, 5) == false && btw_level_at(t, 0, true, 5) == true, "no edges: the line stays as it was");
	/* an RX FIFO word's bytes */
	CHECK(btw_rx_word_bytes(2 | (1u << 31) | (3u << 28)) == 4, "two words left: the first is whole");
	CHECK(btw_rx_word_bytes(1 | (1u << 31) | (3u << 28)) == 3 && btw_rx_word_bytes(1 | (1u << 31)) == 4 && btw_rx_word_bytes(1) == 4 &&
	    btw_rx_word_bytes(1 | (1u << 31) | (1u << 28)) == 1 && btw_rx_word_bytes(1 | (1u << 31) | (5u << 28)) == 0, "the last word's valid bytes: 3, 0 is 4, no flag 4, 1, more than 4: thrown away");
	/* GPLL0 at 600 MHz: L 31, fraction 0x4000 (1/4): 19.2 MHz x 31.25; post divider 1 (2) gives the 300 MHz the clock's source index 6 is */
	CHECK(btw_fabia_main_hz(31, 0x4000) == 600000000ull && btw_fabia_even_hz(31, 0x4000, 1u << 8) == 300000000ull, "GPLL0 600 MHz, even output 300 MHz");
	CHECK(btw_fabia_even_hz(31, 0x4000, 0) == 600000000ull && btw_fabia_even_hz(31, 0x4000, 3u << 8) == 150000000ull &&
	    btw_fabia_even_hz(31, 0x4000, 7u << 8) == 75000000ull && btw_fabia_even_hz(31, 0x4000, 2u << 8) == 0 && btw_fabia_even_hz(31, 0x4000, (1u << 8) | 2) == 300000000ull,
	    "the post divider table: 1, 2, 4, 8, and 2 is not in it");
	/* the clock the driver programs: 300 MHz x 384/15625 = 7372800, in the register encoding of clk-rcg2.c (N holds ~(n - m), D holds ~n) */
	CHECK(btw_rcg_hz(1 | (6 << 8) | (2 << 12), 384, (~(15625u - 384)) & 0xffff) == 7372800, "the RCG word 0x2601 with M 384 and N 0xc476 is 7.3728 MHz: %u",
	    btw_rcg_hz(0x2601, 384, 0xc476));
	CHECK(((~(15625u - 384)) & 0xffff) == 0xc476, "N register 0xc476 as the phone read it back");
}

static void
baud_codes(void)
{
	/* btqca.h's enum qca_baudrate, and back */
	static const struct { unsigned code, baud; } t[] = { { 0, 115200 }, { 1, 57600 }, { 2, 38400 }, { 3, 19200 }, { 4, 9600 }, { 5, 230400 }, { 6, 250000 }, { 7, 460800 }, { 8, 500000 },
	    { 9, 720000 }, { 0xa, 921600 }, { 0xb, 1000000 }, { 0xc, 1250000 }, { 0xd, 2000000 }, { 0xe, 3000000 }, { 0xf, 4000000 }, { 0x10, 1600000 }, { 0x11, 3200000 }, { 0x12, 3500000 } };

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		CHECK(btw_baud_of_code(t[i].code) == t[i].baud && btw_baud_code(t[i].baud) == (int)t[i].code, "code %#x is %u baud", t[i].code, t[i].baud);
	}
	CHECK(btw_baud_of_code(0x13) == 0 && btw_baud_code(12345) == -1 && btw_baud_code(0) == -1, "no code, no baud");
	{
		uint8_t out[8];
		unsigned n = btw_baud_command(out, sizeof(out), 0x11);

		CHECK(n == 5 && !memcmp(out, "\x01\x48\xfc\x01\x11", 5), "0xfc48 with one parameter, the code");
		n = btw_logging_off_command(out, sizeof(out));
		CHECK(n == 6 && !memcmp(out, "\x01\x17\xfc\x02\x14\x00", 6), "0xfc17, 14 00");
	}
}

static void
clock_table(void)
{
	/* every entry makes exactly the rate it names, from 300 MHz (parent 6) or 600 MHz (parent 1), and its registers fit: M < N <= 16 bits */
	for (unsigned i = 0; i < BTW_SOURCES; i++) {
		const struct btw_source *e = btw_source_at(i);

		CHECK(e != NULL && btw_source_rate(e) == e->hz && e->m < e->n && e->hz <= 128000000, "entry %u: %u Hz from parent %u x %u/%u is %u", i, e ? e->hz : 0, e ? e->parent : 0,
		    e ? e->m : 0, e ? e->n : 0, e ? btw_source_rate(e) : 0);
		/* the register image the driver writes, read back by the DFS arithmetic the driver uses for the log */
		CHECK(e && btw_rcg_hz(e->hid | ((unsigned)e->parent << 8) | (2u << 12), e->m, (~((uint32_t)e->n - e->m)) & 0xffff) == e->hz, "entry %u: the registers read back as %u Hz", i, e ? e->hz : 0);
	}
	CHECK(btw_source_at(BTW_SOURCES) == NULL && btw_source_at(0)->hz == 7372800, "the table ends; its first entry is the 7.3728 MHz of the start");
	/* the source each baud takes at 32 clocks a bit, and the divider on it: exact where the table has an exact one */
	static const struct { uint32_t baud, hz; unsigned div; } want[] = {
		{ 115200, 7372800, 2 }, { 230400, 7372800, 1 }, { 460800, 14745600, 1 }, { 921600, 29491200, 1 }, { 1000000, 64000000, 2 }, { 2000000, 64000000, 1 },
		{ 3000000, 96000000, 1 }, { 3200000, 102400000, 1 }, { 3500000, 112000000, 1 }, { 4000000, 128000000, 1 }, { 1600000, 102400000, 2 },
	};
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		const struct btw_source *e = btw_source_for(want[i].baud, 32);
		unsigned div = e ? btw_uart_divider(e->hz, want[i].baud, 32) : 0;

		CHECK(e != NULL && e->hz == want[i].hz && div == want[i].div && btw_uart_baud(e->hz, div, 32) == want[i].baud, "%u baud at 32x: %u Hz divider %u (wanted %u Hz, %u)", want[i].baud,
		    e ? e->hz : 0, div, want[i].hz, want[i].div);
	}
	/* 3.2 Mbaud is out of reach of the 7.3728 MHz start (its best is 230400), and 720000 baud of every entry */
	CHECK(btw_uart_divider(7372800, 3200000, 32) == 0 && btw_uart_divider(7372800, 230400, 32) == 1 && btw_source_for(720000, 32) == NULL, "what the start source reaches, and what nothing does");
	/* a 16x engine: 3.2 Mbaud takes the 102.4 MHz with the divider 2 */
	CHECK(btw_source_for(3200000, 16) != NULL && btw_source_for(3200000, 16)->hz == 102400000 && btw_uart_divider(102400000, 3200000, 16) == 2, "3.2 Mbaud on a 16x engine: 102.4 MHz, divider 2");
}

static void
debug_log(void)
{
	/* the first bytes of logs/020117-run.log after the firmware: 02 dc 2e ed 01 = H4 ACL, handle 0x2edc, length 0x1ed */
	unsigned length = 0;

	CHECK(btw_debug_acl((const uint8_t *)"\xdc\x2e\xed\x01", &length) && length == 493, "the log's packet: handle 0x2edc, 493 bytes: %u", length);
	CHECK(btw_debug_acl((const uint8_t *)"\xdc\x0e\xed\x01", &length) && length == 493, "the handle's flag bits above the low 12 are not looked at");
	CHECK(!btw_debug_acl((const uint8_t *)"\x01\x00\x05\x00", &length) && !btw_debug_acl((const uint8_t *)"\xdc\x2e\x00\x00", &length) &&
	    !btw_debug_acl((const uint8_t *)"\xdc\x2e\x01\x09", &length), "another handle, no bytes, and more than 2048 are not the log");
}

/* The garbage of logs/020117-run.log as a chip at another baud would give it: a receiver at 115200 samples a valid event sent at B, mid-bit, as a UART does. None
 * of the usual bauds turns an event into the stream that was seen (02 dc 2e ed 01 e9 01 ...: the ACL header of the log, its length 0x1ed, records after it). */
static unsigned
rx_as(const uint8_t *data, unsigned n, uint32_t chip_baud, uint32_t host_baud, uint8_t *out, unsigned room)
{
	static uint8_t lv[4096];
	unsigned total = 0, got = 0;
	double cb = 1.0 / chip_baud, hb = 1.0 / host_baud;

	for (unsigned i = 0; i < n && total + 10 < sizeof(lv); i++) {          /* the line: start bit low, eight data bits low bit first, stop bit high */
		lv[total++] = 0;
		for (unsigned k = 0; k < 8; k++) {
			lv[total++] = (data[i] >> k) & 1;
		}
		lv[total++] = 1;
	}
	for (double t = 0; t < total * cb;) {
		unsigned idx = (unsigned)(t / cb), v = 0;

		if (idx >= total || lv[idx] == 1) {
			t += cb / 16;                                                   /* idle: look again a little later */
			continue;
		}
		for (unsigned k = 0; k < 8; k++) {                                  /* a falling edge: sample the middle of each of the host's bits */
			unsigned j = (unsigned)((t + hb * (k + 1.5)) / cb);

			v |= (unsigned)(j < total ? lv[j] : 1) << k;
		}
		if (got < room) {
			out[got++] = (uint8_t)v;
		}
		t += hb * 9.5;
	}
	return got;
}

static void
garbage_model(void)
{
	/* the valid answers the chip sent before: HCI_Reset's event and the version event; the stream that was seen starts 02 dc 2e ed 01 */
	static const uint8_t reset_ev[] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
	static const uint8_t version_ev[] = { 0x04, 0xff, 0x0e, 0x00, 0x02, 0x0a, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01, 0x02, 0x40, 0x01, 0x02, 0x40 };
	static const uint32_t bauds[] = { 57600, 230400, 460800, 921600, 1000000, 2000000, 3000000, 3200000 };
	static const uint8_t seen[] = { 0x02, 0xdc, 0x2e, 0xed, 0x01 };

	for (unsigned i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
		uint8_t out[40];
		unsigned n = rx_as(reset_ev, sizeof(reset_ev), bauds[i], 115200, out, sizeof(out)), m = rx_as(version_ev, sizeof(version_ev), bauds[i], 115200, out, sizeof(out));

		CHECK(bauds[i] < 115200 || (n < 8 && m < 20), "a chip at %u baud: %u and %u bytes", bauds[i], n, m);
		n = rx_as(reset_ev, sizeof(reset_ev), bauds[i], 115200, out, sizeof(out));
		CHECK(n < sizeof(seen) || memcmp(out, seen, sizeof(seen)) != 0, "a chip at %u baud does not make 02 dc 2e ed 01 of an HCI_Reset event", bauds[i]);
	}
	/* (and the reverse reading, the ACL header sent at 115200 and read at the others, never gives the event a chip would have sent) */
	{
		uint8_t out[40];
		unsigned n = rx_as(seen, sizeof(seen), 115200, 115200, out, sizeof(out));

		CHECK(n == sizeof(seen) && !memcmp(out, seen, n), "the model reads a chip at its own baud exactly: %u bytes", n);
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = {
		{ "steps", steps }, { "commands", commands }, { "addresses", addresses }, { "answers", answers }, { "versions", versions }, { "segment_answers", segment_answers },
		{ "nvm_shape", nvm_shape }, { "nvm_bounds", nvm_bounds }, { "nvm_patch", nvm_patch }, { "header_words", header_words },
		{ "hearing", hearing }, { "dfs", dfs }, { "uart_divider", uart_divider }, { "probe_math", probe_math }, { "real_files", real_files },
		{ "baud_codes", baud_codes }, { "clock_table", clock_table }, { "debug_log", debug_log }, { "garbage_model", garbage_model },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
			printf("%s\n", all[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (!strcmp(argv[1], all[i].name)) {
			all[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
