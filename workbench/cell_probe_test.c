/*
 * The cell probe's parsing and its list of what may be sent (drivers/board/cell_probe.h): the requests it may make
 * ask and nothing else, the answers are read with every length checked, and a modem that sends what is cut short,
 * lying or the wrong kind is refused, never read past.
 *
 *   cell_probe_test SCENARIO
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board/cell_probe.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* a response from the modem: header (kind, transaction, message, length), then the TLVs given; n is what the length field says */
static unsigned
make(uint8_t *out, uint16_t msg, const uint8_t *tlvs, unsigned n)
{
	out[0] = 2;
	out[1] = 1;
	out[2] = 0;
	out[3] = (uint8_t)msg;
	out[4] = (uint8_t)(msg >> 8);
	out[5] = (uint8_t)n;
	out[6] = (uint8_t)(n >> 8);
	memcpy(out + 7, tlvs, n);
	return 7 + n;
}

static unsigned
tlv(uint8_t *out, uint8_t type, const uint8_t *v, unsigned n)
{
	out[0] = type;
	out[1] = (uint8_t)n;
	out[2] = (uint8_t)(n >> 8);
	memcpy(out + 3, v, n);
	return 3 + n;
}

static void
may_send(void)
{
	CHECK(cell_probe_may_send(CELL_QMI_DMS, CELL_DMS_GET_OPERATING_MODE), "DMS Get Operating Mode is a read");
	CHECK(cell_probe_may_send(CELL_QMI_DMS, CELL_DMS_GET_REVISION), "DMS Get Revision is a read");
	CHECK(cell_probe_may_send(CELL_QMI_UIM, CELL_UIM_GET_CARD_STATUS), "UIM Get Card Status is a read");
	CHECK(!cell_probe_may_send(CELL_QMI_DMS, 0x002e), "DMS Set Operating Mode is a write and must be refused");
	CHECK(!cell_probe_may_send(CELL_QMI_UIM, 0x0046), "UIM Switch Slot must be refused");
	CHECK(!cell_probe_may_send(CELL_QMI_UIM, 0x0038), "UIM Change Provisioning Session must be refused");
	CHECK(!cell_probe_may_send(CELL_QMI_DMS, CELL_UIM_GET_CARD_STATUS), "a message is only allowed on its own service");
	CHECK(!cell_probe_may_send(CELL_QMI_UIM, CELL_DMS_GET_REVISION), "a message is only allowed on its own service");
	CHECK(!cell_probe_may_send(16, CELL_DMS_GET_REVISION), "an unknown service is refused");
	CHECK(!cell_probe_may_send(CELL_QMI_DMS, 0x0022), "DMS Get Model (0x0022) is not sent");
	CHECK(cell_probe_may_send(CELL_QMI_DMS, CELL_DMS_GET_IDS), "DMS Get IDs (the IMEI) asks only: allowed");
	CHECK(!cell_probe_may_send(CELL_QMI_UIM, CELL_DMS_GET_IDS), "0x0025 to the SIM service is refused");
	CHECK(!cell_probe_may_send(CELL_QMI_DMS, 0x0024), "DMS Get MSISDN (0x0024) is not sent");
	CHECK(cell_probe_mode_quiet(1) && cell_probe_mode_quiet(3) && cell_probe_mode_quiet(6), "low power, offline and persistent low power are quiet");
	CHECK(!cell_probe_mode_quiet(0) && !cell_probe_mode_quiet(2) && !cell_probe_mode_quiet(7) && !cell_probe_mode_quiet(-1),
	    "online, factory test, mode-only LPM and not read are not quiet");
	/* factory test is read at only with dms_lpm off, or once the low-power request has been read back (phase 4) */
	CHECK(cell_probe_mode_ready(1, true, 0) && cell_probe_mode_ready(6, false, 0), "quiet modes are read at");
	CHECK(cell_probe_mode_ready(2, false, 0) && cell_probe_mode_ready(2, true, 4), "factory test is read at with dms_lpm off or after the request");
	CHECK(!cell_probe_mode_ready(2, true, 0) && !cell_probe_mode_ready(2, true, 3), "factory test waits for the request to be read back");
	CHECK(!cell_probe_mode_ready(0, true, 4) && !cell_probe_mode_ready(0, false, 0) && !cell_probe_mode_ready(4, false, 0) &&
	    !cell_probe_mode_ready(5, true, 4) && !cell_probe_mode_ready(7, true, 4) && !cell_probe_mode_ready(-1, false, 0),
	    "online, resetting, shutting down, mode-only LPM and not read are refused");
}

static void
tlvs(void)
{
	static const uint8_t one[1] = { 0x2a }, res[4] = { 0x0a, 0, 0x03, 0 }, two[2] = { 0, 0 };
	uint8_t body[16], msg[32], bad[12] = { 2, 1, 0, 0x2d, 0, 9, 0, 0x01, 0x20, 0 };
	uint32_t n = 0;
	unsigned b, len;
	const uint8_t *got;
	uint16_t result = 9, error = 9;

	/* a TLV of type 1 then one of type 2 */
	b = tlv(body, 0x01, one, 1);
	b += tlv(body + b, 0x02, res, 4);
	len = make(msg, 0x2d, body, b);
	got = cell_tlv(msg, len, 0x01, &n);
	CHECK(got != NULL && n == 1 && got[0] == 0x2a, "TLV 1 is found with its length");
	CHECK(cell_tlv(msg, len, 0x03, &n) == NULL, "a TLV that is not there is not found");
	CHECK(cell_result(msg, len, &result, &error) && result == 0x0a && error == 3, "result and error TLV read");

	/* a result TLV of two bytes is refused */
	b = tlv(body, 0x02, two, 2);
	len = make(msg, 0x2d, body, b);
	CHECK(!cell_result(msg, len, &result, &error), "a result TLV of two bytes is refused");

	/* a TLV whose length runs past the message is refused, and nothing past the end is read */
	CHECK(cell_tlv(bad, 10, 0x01, &n) == NULL, "a TLV longer than the message is refused");
	CHECK(cell_tlv(bad, 6, 0x01, &n) == NULL, "a message shorter than its header has no TLVs");
}

static void
revision(void)
{
	uint8_t msg[96], body[64];
	char out[16];
	unsigned b, k;

	b = tlv(body, 0x01, (const uint8_t *)"MPSS.AT.4.0", 11);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == 11 && strcmp(out, "MPSS.AT.4.0") == 0, "the revision string is read as it is: '%s' %u", out, k);

	/* a zero ends the string; what cannot be printed is shown as '?' */
	b = tlv(body, 0x01, (const uint8_t *)"AB\0CD", 5);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == 2 && strcmp(out, "AB") == 0, "a zero ends the revision: '%s'", out);
	b = tlv(body, 0x01, (const uint8_t *)"X\x01\xff" "Y", 4);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == 4 && strcmp(out, "X??Y") == 0, "what cannot be printed is '?': '%s'", out);

	/* longer than the buffer: cut, zero-ended, the buffer never overrun */
	b = tlv(body, 0x01, (const uint8_t *)"0123456789ABCDEFGHIJ", 20);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == sizeof(out) - 1 && out[k] == 0 && strcmp(out, "0123456789ABCDE") == 0, "a long revision is cut to the buffer");
	CHECK(cell_string(msg, make(msg, 0x23, body, b), 0x01, out, 0) == 0, "a zero-size buffer takes nothing");

	/* a missing or empty TLV is nothing */
	b = tlv(body, 0x02, (const uint8_t *)"\0\0\0\0", 4);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == 0 && out[0] == 0, "a missing revision is empty");
	b = tlv(body, 0x01, (const uint8_t *)"", 0);
	k = cell_string(msg, make(msg, 0x23, body, b), 0x01, out, sizeof(out));
	CHECK(k == 0 && out[0] == 0, "an empty revision is empty");
}

static void
imei(void)
{
	/* the result, an empty ESN (0x10), then the IMEI (0x11); 15 made-up digits */
	const uint8_t body[] = { 0x02, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, '0', 0x11, 15, 0, '1','2','3','4','5','6','7','8','9','0','1','2','3','4','5' };
	uint8_t msg[64];
	char out[32];
	unsigned len = make(msg, CELL_DMS_GET_IDS, body, sizeof(body));

	CHECK(cell_string(msg, len, 0x11, out, sizeof(out)) == 15 && strcmp(out, "123456789012345") == 0, "the IMEI is read: %s", out);
	CHECK(cell_string(msg, len - 1, 0x11, out, sizeof(out)) == 0 && out[0] == 0, "an IMEI cut short is not taken: %s", out);
	CHECK(cell_string(msg, make(msg, CELL_DMS_GET_IDS, body, 11), 0x11, out, sizeof(out)) == 0, "no IMEI in the answer reads as none");
}

static void
card(void)
{
	uint8_t msg[96], body[64];
	/* four 16-bit indices, the slot count, then per slot: card state, UPIN state, UPIN retries, PUK retries, error, applications;
	 * per application: 7 bytes, its AID, 7 more */
	uint8_t one_present[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1, 1, 1, 3, 3, 0, 0 };
	uint8_t absent[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1, 0, 0, 0, 0, 0, 0 };
	uint8_t error[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1, 2, 0, 0, 0, 0, 0 };
	uint8_t two_slots[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2,
	    0, 1, 0, 0, 0, 0,                                   /* slot 1: absent, no applications */
	    1, 1, 3, 3, 0, 1,                                   /* slot 2: present, one application */
	    2, 7, 0, 0, 0, 0, 2, 0xaa, 0xbb, 1, 2, 3, 3, 3, 10, 10 };
	uint8_t none[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	uint8_t no_count[] = { 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	int state[CELL_SLOTS_MAX];
	unsigned b;

	b = tlv(body, 0x10, one_present, sizeof(one_present));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 1 && state[0] == 1 && state[1] == -1,
	    "one present card in slot 1: %d", state[0]);
	b = tlv(body, 0x10, absent, sizeof(absent));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 1 && state[0] == 0, "an absent card is 0");
	b = tlv(body, 0x10, error, sizeof(error));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 1 && state[0] == 2, "a card error is 2");
	b = tlv(body, 0x10, two_slots, sizeof(two_slots));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 2 && state[0] == 0 && state[1] == 1,
	    "a card in slot 2, past slot 1 and its application, is read: %d %d", state[0], state[1]);
	b = tlv(body, 0x10, two_slots, 20);
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 2 && state[0] == 0 && state[1] == -1,
	    "slot 2 cut off: its state is not read");
	b = tlv(body, 0x10, two_slots, 30);
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 2 && state[1] == 1,
	    "slot 2 cut inside its application: its state is still there");
	b = tlv(body, 0x10, two_slots, sizeof(two_slots));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, 1) == 2 && state[0] == 0, "a cap of one slot keeps slot 1");
	b = tlv(body, 0x10, none, sizeof(none));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == 0 && state[0] == -1, "no slots: none read");
	b = tlv(body, 0x10, no_count, sizeof(no_count));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == -1 && state[0] == -1, "no slot count: nothing read");
	b = tlv(body, 0x02, one_present, sizeof(one_present));
	CHECK(cell_card_states(msg, make(msg, 0x2f, body, b), state, CELL_SLOTS_MAX) == -1 && state[0] == -1, "no card TLV: nothing read");

	/* every cut of the two-slot answer, in a heap buffer of exactly its length: the sanitizers see any read past it */
	for (unsigned k = 0; k <= sizeof(two_slots); k++) {
		unsigned l = tlv(body, 0x10, two_slots, k), total = make(msg, 0x2f, body, l);
		uint8_t *exact = malloc(total);

		CHECK(exact != NULL, "no memory for the cut answer");
		if (exact != NULL) {
			memcpy(exact, msg, total);
			(void)cell_card_states(exact, total, state, CELL_SLOTS_MAX);
			free(exact);
		}
	}

	CHECK(strcmp(cell_sim_text(0), "no") == 0 && strcmp(cell_sim_text(1), "yes") == 0, "absent is no, present is yes");
	CHECK(strcmp(cell_sim_text(2), "card error") == 0 && strcmp(cell_sim_text(-1), "not read") == 0, "error and not read");
}

static void
services(void)
{
	uint32_t list[CELL_SERVICES_MAX];
	unsigned n = 0, i;

	n = cell_note_service(list, n, 14);
	n = cell_note_service(list, n, 64);
	n = cell_note_service(list, n, 14);
	CHECK(n == 2 && list[0] == 14 && list[1] == 64, "a service is kept once: %u", n);
	for (i = 0; i < 80; i++) {
		n = cell_note_service(list, n, 1000 + i);
	}
	CHECK(n == CELL_SERVICES_MAX, "the list stops at its size: %u", n);
}

/* random answers, cut and lying: nothing read past the message, no crash under the sanitizers */
static void
fuzz(void)
{
	uint8_t msg[200];
	char out[64];
	uint32_t seed = 12345;

	for (unsigned round = 0; round < 200000; round++) {
		unsigned len = 0;
		uint32_t n;

		seed = seed * 1103515245u + 12345u;
		len = (seed >> 16) % (sizeof(msg) + 1);
		for (unsigned i = 0; i < len; i++) {
			seed = seed * 1103515245u + 12345u;
			msg[i] = (uint8_t)(seed >> 16);
		}
		n = 0;
		(void)cell_tlv(msg, len, 0x10, &n);
		if (n > len) {
			failures++;
			fprintf(stderr, "FAIL: a TLV longer than the message was returned\n");
			return;
		}
		(void)cell_string(msg, len, 0x01, out, sizeof(out));
		(void)cell_string(msg, len, 0x11, out, sizeof(out));
		{
			int state[CELL_SLOTS_MAX];

			(void)cell_card_states(msg, len, state, CELL_SLOTS_MAX);
		}
		{
			uint16_t r, e;

			(void)cell_result(msg, len, &r, &e);
		}
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "may_send", may_send }, { "tlvs", tlvs }, { "revision", revision }, { "imei", imei }, { "card", card },
		{ "services", services }, { "fuzz", fuzz },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
