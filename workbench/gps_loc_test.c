/*
 * The GPS session's QMI LOC messages (drivers/board/loc_qmi.h): what is sent, what is read back from the modem,
 * the session's steps, and a modem that sends what is cut short, lying or the wrong kind.
 *
 *   gps_loc_test SCENARIO
 */
#include <stdio.h>
#include <stdlib.h>
#include "board/loc_qmi.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* a datagram from the modem: kind, transaction, message, then n bytes of TLVs (the length field is what the caller says) */
static unsigned
make(uint8_t *out, uint8_t kind, uint16_t txn, uint16_t msg, const uint8_t *t, unsigned n)
{
	out[0] = kind;
	out[1] = (uint8_t)txn;
	out[2] = (uint8_t)(txn >> 8);
	out[3] = (uint8_t)msg;
	out[4] = (uint8_t)(msg >> 8);
	out[5] = (uint8_t)n;
	out[6] = (uint8_t)(n >> 8);
	if (n != 0) {
		memcpy(out + 7, t, n);
	}
	return 7 + n;
}

/* a reply's result TLV: result 0, error 0 */
static const uint8_t OK_TLV[7] = { 0x02, 0x04, 0x00, 0, 0, 0, 0 };

static unsigned
put(uint8_t *p, uint8_t type, uint64_t value, unsigned width)
{
	return loc_put_tlv(p, type, value, width);
}

static void
encoding(void)
{
	uint8_t q[128];
	unsigned n;

	n = loc_build_request(q, sizeof(q), 0x0102, LOC_MSG_REG_EVENTS);
	CHECK(n == 18, "register events is 18 bytes, got %u", n);
	CHECK(memcmp(q, "\x00\x02\x01\x21\x00\x0b\x00\x01\x08\x00\x83\x01\x00\x00\x00\x00\x00\x00", 18) == 0,
	    "register events: header, then the mask 0x183 as TLV 1 of 8 bytes");

	n = loc_build_request(q, sizeof(q), 7, LOC_MSG_SET_MODE);
	CHECK(n == 14 && q[3] == 0x4a && q[5] == 7 && q[7] == 0x01 && q[8] == 0x04 && q[10] == 4,
	    "set operation mode: standalone (4) as TLV 1");

	n = loc_build_request(q, sizeof(q), 9, LOC_MSG_START);
	CHECK(n == 39 && q[3] == 0x22 && q[5] == 32, "start is 39 bytes, got %u", n);
	CHECK(q[7] == 0x01 && q[8] == 0x01 && q[10] == LOC_SESSION_ID, "start: session 1 first");
	CHECK(q[32] == 0x13 && q[33] == 4 && q[35] == 0xe8 && q[36] == 0x03, "start: interval 1000 ms as TLV 0x13");

	n = loc_build_request(q, sizeof(q), 3, LOC_MSG_STOP);
	CHECK(n == 11 && q[3] == 0x23 && q[5] == 4 && q[7] == 0x01 && q[8] == 1 && q[10] == LOC_SESSION_ID, "stop: session 1");

	CHECK(loc_build_request(q, sizeof(q), 1, 0x3a) == 0, "engine lock (0x3a): not made here");
	CHECK(loc_build_request(q, sizeof(q), 1, 0x38) == 0, "no time injection (0x38)");
	CHECK(loc_build_request(q, sizeof(q), 1, 0xa7) == 0, "no XTRA (0xa7)");
	CHECK(loc_build_request(q, 10, 1, LOC_MSG_START) == 0, "a buffer that is too small: nothing");
}

static void
reading(void)
{
	struct loc_reply r;
	uint8_t d[64];
	unsigned n = make(d, 2, 5, LOC_MSG_START, OK_TLV, 7);

	CHECK(n == 14 && loc_read(d, n, &r) && r.kind == 2 && r.txn == 5 && r.message == LOC_MSG_START && r.result &&
	    r.code == 0, "a reply with result 0");
	for (unsigned k = 0; k < n; k++) {
		CHECK(!loc_read(d, k, &r), "a reply cut to %u bytes: not taken", k);
	}
	d[5] = 6;
	CHECK(!loc_read(d, n, &r), "a length that does not match what arrived: not taken");
	d[5] = 7;
	d[8] = 0xff;                                     /* a TLV that says it is 255 bytes long in 4 bytes of value */
	CHECK(!loc_read(d, n, &r), "a TLV past the end: not taken");
	d[0] = 3;
	CHECK(!loc_read(d, n, &r), "a kind that is neither reply nor indication: not taken");
	CHECK(!loc_read(d, 0, &r), "nothing: not taken");
	{
		uint8_t padded[16] = { 0 };                  /* a 14-byte reply in a 16-byte chunk, the modem pads it to 4 bytes */

		make(padded, 2, 5, LOC_MSG_START, OK_TLV, 7);
		CHECK(!loc_read(padded, 16, &r), "a reply with its padded chunk length: not taken (the caller passes the QRTR size)");
		CHECK(loc_read(padded, 14, &r) && r.result, "the same reply with its QRTR size: read");
	}
	{
		uint8_t hostile[10] = { 4, 0, 0, 0x24, 0, 0x03, 0, 0x10, 0xff, 0xff };
		CHECK(!loc_read(hostile, 10, &r), "a 16-bit TLV length far past the end: not taken");
		uint8_t trailing[9] = { 4, 0, 0, 0x01, 0, 0x02, 0, 0x01, 0x00 };
		CHECK(!loc_read(trailing, 9, &r), "two bytes of a TLV header at the end: not taken");
	}
}

static void
position(void)
{
	struct loc_reply r;
	uint8_t t[80], d[128];
	unsigned k = 0;

	k += put(t + k, 0x01, 0, 4);                        /* status 0 */
	k += put(t + k, 0x10, 0x4046800000000000ull, 8);    /* latitude: never logged */
	k += put(t + k, 0x11, 0x4066800000000000ull, 8);
	k += put(t + k, 0x12, 0x3f800000u, 4);              /* accuracy 1.0 m */
	k += put(t + k, 0x23, 1, 4);                        /* technology used: satellite */
	k += put(t + k, 0x25, 1000000, 8);                  /* UTC, ms */
	t[k] = 0x2c; t[k + 1] = 5; t[k + 2] = 0; t[k + 3] = 2; t[k + 4] = 5; t[k + 5] = 0; t[k + 6] = 6; t[k + 7] = 0; k += 8;
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r), "a position report read");
	CHECK(r.has_status && r.code == 0 && r.has_fix && r.accuracy_bits == 0x3f800000u && r.utc_ms == 1000000 &&
	    r.used == 2, "its status, fix, accuracy, UTC and used count");

	t[k - 8 + 3] = 4;                                   /* the used list says 4 satellites in the space of 2 */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && r.used == 0, "a used count that does not fit: not believed");

	k = put(t, 0x01, 0, 4);
	k += put(t + k, 0x10, 0x4046800000000000ull, 8);    /* latitude only */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && !r.has_fix, "no longitude or accuracy: no fix");

	k = put(t, 0x01, 0, 4);                             /* a cell fix: a position with no satellite in use is not a fix */
	k += put(t + k, 0x10, 0x4046800000000000ull, 8);
	k += put(t + k, 0x11, 0x4066800000000000ull, 8);
	k += put(t + k, 0x12, 0x3f800000u, 4);
	k += put(t + k, 0x23, 2, 4);                        /* technology: cellular only */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && !r.has_fix, "a cell-only position is not a fix");

	k -= 7;                                             /* no technology TLV at all: not a fix either */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && !r.has_fix, "no technology: not a fix");
}

static void
satellites(void)
{
	struct loc_reply r;
	uint8_t t[60], d[80];

	memset(t, 0, sizeof(t));
	t[0] = 0x10; t[1] = 57; t[2] = 0; t[3] = 2;         /* two satellites: 1 + 2 * 28 = 57 bytes */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_SV_INFO, t, 60), &r) && r.sv == 2, "an SV report of two satellites");

	t[3] = 3;                                           /* three in the space of two */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_SV_INFO, t, 60), &r) && r.sv == 0, "an SV count that does not fit: not believed");

	t[3] = 0xff;
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_SV_INFO, t, 60), &r) && r.sv == 0, "an SV count of 255: not believed");
}

/* a session from the first step to running, and the reply's transaction and message set from the request in flight */
static void
session(void)
{
	struct loc_session s = { 0 };
	struct loc_reply r;
	uint8_t d[64];
	uint16_t m;
	const uint16_t want[] = { LOC_MSG_SET_MODE, LOC_MSG_START, 0 };

	CHECK(loc_step(&s, NULL) == 0, "no modem service yet: nothing asked");
	s.phase = LOC_FOUND;
	s.node = 0;
	s.port = 86;
	m = loc_step(&s, NULL);
	CHECK(m == LOC_MSG_REG_EVENTS && s.phase == LOC_SETUP && s.pending == m, "the first step is the event mask");

	for (unsigned i = 0; i < 3; i++) {
		uint16_t txn = s.txn;

		CHECK(loc_read(d, make(d, 2, txn - 1, m, OK_TLV, 7), &r) && loc_step(&s, &r) == 0 && s.pending == m,
		    "step %u: a reply to an old transaction is ignored", i);
		CHECK(loc_read(d, make(d, 2, txn, LOC_MSG_STOP, OK_TLV, 7), &r) && loc_step(&s, &r) == 0 && s.pending == m,
		    "step %u: a reply to another message is ignored", i);
		CHECK(loc_read(d, make(d, 2, txn, m, OK_TLV, 7), &r) && r.result, "step %u: the reply read", i);
		m = loc_step(&s, &r);
		CHECK(m == want[i], "step %u: next is %#x, got %#x", i, want[i], m);
		CHECK(loc_step(&s, &r) == 0 && s.pending == m, "step %u: the same reply again is not in flight", i);
	}
	CHECK(s.phase == LOC_RUNNING, "the start accepted: running");
}

static void
running(void)
{
	struct loc_session s = { 0 };
	struct loc_reply r;
	uint8_t t[64], d[96];
	unsigned k;

	s.phase = LOC_RUNNING;
	{
		uint8_t u[64];
		unsigned j = put(u, 0x01, 3, 4);                /* a status of 3: a position, but not a fix */

		j += put(u + j, 0x10, 0x4046800000000000ull, 8);
		j += put(u + j, 0x11, 0x4066800000000000ull, 8);
		j += put(u + j, 0x12, 0x41200000u, 4);
		j += put(u + j, 0x23, 1, 4);
		CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, u, j), &r) && r.has_fix && r.code == 3, "a report with status 3");
		CHECK(loc_indication(&s, &r) == LOC_STATUS_NEW && s.fixes == 0 && s.reports == 1, "a status other than 0 is no fix");
		CHECK(loc_indication(&s, &r) == 0 && s.reports == 2, "the same status again: not new");
	}
	k = put(t, 0x01, 0, 4);
	k += put(t + k, 0x10, 0x4046800000000000ull, 8);
	k += put(t + k, 0x11, 0x4066800000000000ull, 8);
	k += put(t + k, 0x12, 0x41200000u, 4);              /* 10 m */
	k += put(t + k, 0x23, 1, 4);
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && r.has_fix, "a position report");
	CHECK(loc_indication(&s, &r) == (LOC_NEW_FIX | LOC_STATUS_NEW) && s.fixes == 1 && s.reports == 3,
	    "the first fix is flagged, and the status change with it");
	CHECK(loc_indication(&s, &r) == 0 && s.fixes == 2 && s.reports == 4, "the next fix is counted, not flagged");
	{
		uint8_t o[16];
		unsigned j = put(o, 0x01, 0, 4);

		j += put(o + j, 0x02, 2, 1);                    /* another session's report: not ours */
		CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, o, j), &r) && r.session == 2, "a report of session 2 read");
		CHECK(loc_indication(&s, &r) == 0 && s.reports == 4, "a report of another session is not counted");
	}

	k = put(t, 0x01, 0, 4);                             /* no fix: the report counts, the fix does not */
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_POSITION, t, k), &r) && !r.has_fix, "a report without a position");
	CHECK(loc_indication(&s, &r) == 0 && s.fixes == 2 && s.reports == 5, "a report without a position counts as a report");

	k = put(t, 0x01, 2, 4);
	CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_ENGINE_STATE, t, k), &r), "an engine state read");
	CHECK(loc_indication(&s, &r) == LOC_ENGINE_NEW, "the first engine state is new");
	CHECK(loc_indication(&s, &r) == 0, "the same state again: not new");

	{
		uint8_t e[8] = { 0x10, 1, 0, 0 };           /* an SV report of 0 satellites: a result, counted */

		CHECK(loc_read(d, make(d, 4, 0, LOC_MSG_SV_INFO, e, 4), &r) && r.sv == 0, "an empty SV report read");
		CHECK(loc_indication(&s, &r) == 0 && s.sv_reports == 1 && s.sv_seen == 0, "an empty SV report is counted");
	}

	CHECK(loc_stop(&s) == LOC_MSG_STOP && s.phase == LOC_STOPPING, "stop asked");
	CHECK(loc_stop(&s) == 0, "a second stop asks nothing");
	CHECK(loc_read(d, make(d, 2, s.txn, LOC_MSG_STOP, OK_TLV, 7), &r) && loc_step(&s, &r) == 0 && s.phase == LOC_FOUND,
	    "the stop's reply ends the session");
	CHECK(loc_indication(&s, &r) == 0, "nothing counts once stopped");
}

static void
refused(void)
{
	struct loc_session s = { 0 };
	struct loc_reply r;
	uint8_t d[32], bad[7] = { 0x02, 0x04, 0x00, 0x2a, 0x00, 0x00, 0x00 };

	s.phase = LOC_FOUND;
	CHECK(loc_step(&s, NULL) == LOC_MSG_REG_EVENTS, "setup");
	CHECK(loc_read(d, make(d, 2, s.txn, LOC_MSG_REG_EVENTS, bad, 7), &r) && r.code == 0x2a0000u, "a refusal read");
	CHECK(loc_step(&s, &r) == 0 && s.phase == LOC_FOUND && s.refused == 0x2a0000u, "a refused reply: back to found");
	CHECK(loc_stop(&s) == 0, "nothing running: nothing to stop");

	s.phase = LOC_FOUND;
	CHECK(loc_step(&s, NULL) == LOC_MSG_REG_EVENTS, "setup again");
	CHECK(loc_read(d, make(d, 2, s.txn, LOC_MSG_REG_EVENTS, OK_TLV, 0), &r) && !r.result, "a reply without a result TLV");
	CHECK(loc_step(&s, &r) == 0 && s.phase == LOC_FOUND, "a reply without a result: not a success");

}

static void
floats(void)
{
	uint32_t cm = 0;

	CHECK(loc_metres_to_cm(0x3f800000u, &cm) && cm == 100, "1.0 m is 100 cm, got %u", cm);
	CHECK(loc_metres_to_cm(0x3f000000u, &cm) && cm == 50, "0.5 m is 50 cm, got %u", cm);
	CHECK(loc_metres_to_cm(0x41480000u, &cm) && cm == 1250, "12.5 m is 1250 cm, got %u", cm);
	CHECK(loc_metres_to_cm(0x00000000u, &cm) && cm == 0, "zero");
	CHECK(loc_metres_to_cm(0x00000001u, &cm) && cm == 0, "a subnormal");
	CHECK(loc_metres_to_cm(0x7f7fffffu, &cm) && cm == UINT32_MAX, "the largest float saturates");
	CHECK(!loc_metres_to_cm(0xbf800000u, &cm), "a negative accuracy is refused");
	CHECK(!loc_metres_to_cm(0x7f800000u, &cm), "infinity is refused");
	CHECK(!loc_metres_to_cm(0x7fc00000u, &cm), "NaN is refused");
}

static void
ages(void)
{
	uint32_t age = 0;

	CHECK(loc_age_ms(5000, 9000, &age) && age == 4000, "four seconds old");
	CHECK(!loc_age_ms(0, 9000, &age), "no UTC: no age");
	CHECK(!loc_age_ms(9000, 5000, &age), "in the future: no age (the clock is not set)");
	CHECK(!loc_age_ms(1000, 1000 + 86400000ull, &age), "a day old: not believed");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "encoding", encoding }, { "reading", reading }, { "position", position }, { "satellites", satellites },
		{ "session", session }, { "running", running }, { "refused", refused }, { "floats", floats }, { "ages", ages },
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
