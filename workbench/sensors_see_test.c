/*
 * The DSP's sensors (drivers/board/sensors_see.h), as it is: the messages we send, byte for byte; the ones that come back,
 * taken apart in every way the DSP may send them (floats packed or one by one, unknown fields, events batched) and in
 * none that the bytes allow past their end; a float's bits turned into thousandths with integers only, against the
 * host's own arithmetic; and the client's steps -- the service appears, the sensors are asked for, the ones to stream are
 * configured, the events counted, the service goes, the run ends -- against a made-up service.
 *
 *   sensors_see_test SCENARIO
 */
#include "fakekernel.h"
#include "board/sensors_see.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t
bits_of(float f)
{
	uint32_t b;

	memcpy(&b, &f, 4);
	return b;
}

static long long
rounded(double v)
{
	return (long long)(v < 0 ? v - 0.5 : v + 0.5);
}

static void
same_bytes(const uint8_t *got, uint32_t got_length, const char *hex, const char *what)
{
	uint8_t want[256];
	uint32_t n = 0;

	for (const char *c = hex; c[0] != 0 && c[1] != 0; c += 2) {
		unsigned v;

		sscanf(c, "%2x", &v);
		want[n++] = (uint8_t)v;
	}
	CHECK(got_length == n && memcmp(got, want, n < got_length ? n : got_length) == 0, "%s: got %u bytes, wanted %u (%s)", what,
	    got_length, n, hex);
	if (got_length != n || memcmp(got, want, n < got_length ? n : got_length) != 0) {
		for (uint32_t i = 0; i < got_length; i++) {
			fprintf(stderr, "%02x", got[i]);
		}
		fprintf(stderr, "\n");
	}
}

/* ---- floats ----------------------------------------------------------------------------------- */

static void
floats(void)
{
	/* a few by hand */
	CHECK(see_f32_scaled(bits_of(9.80665f), SEE_MILLI_Q16) == 9807, "9.80665 m/s2 is 9807 thousandths: %d",
	    see_f32_scaled(bits_of(9.80665f), SEE_MILLI_Q16));
	CHECK(see_f32_scaled(bits_of(9.80665f), SEE_MG_PER_MS2_Q16) == 1000, "9.80665 m/s2 is 1000 milli-g: %d",
	    see_f32_scaled(bits_of(9.80665f), SEE_MG_PER_MS2_Q16));
	CHECK(see_f32_scaled(bits_of(-9.80665f), SEE_MG_PER_MS2_Q16) == -1000, "face down: -1000");
	CHECK(see_f32_scaled(0, SEE_MILLI_Q16) == 0 && see_f32_scaled(0x80000000u, SEE_MILLI_Q16) == 0, "zero and minus zero");
	CHECK(see_f32_scaled(0x00000001u, SEE_MILLI_Q16) == 0, "a subnormal is 0");
	CHECK(see_f32_scaled(0x7fc00000u, SEE_MILLI_Q16) == 0, "NaN is 0");
	CHECK(see_f32_scaled(0x7f800000u, SEE_MILLI_Q16) == 0x7fffffff, "+infinity is held");
	CHECK(see_f32_scaled(0xff800000u, SEE_MILLI_Q16) == (int32_t)0x80000000u, "-infinity is held");
	CHECK(see_f32_scaled(bits_of(1e30f), SEE_MILLI_Q16) == 0x7fffffff, "1e30 is held");
	CHECK(see_f32_scaled(bits_of(-1e30f), SEE_MILLI_Q16) == (int32_t)0x80000000u, "-1e30 is held");
	CHECK(see_f32_scaled(bits_of(1e-9f), SEE_MILLI_Q16) == 0, "1e-9 is 0");
	CHECK(see_f32_scaled(bits_of(0.0004f), SEE_MILLI_Q16) == 0 && see_f32_scaled(bits_of(0.0006f), SEE_MILLI_Q16) == 1, "rounding");
	CHECK(see_f32_scaled(bits_of(-0.0006f), SEE_MILLI_Q16) == -1, "rounding, negative");
	CHECK(see_f32_scaled(bits_of(2147483.0f), SEE_MILLI_Q16) == 2147483000, "just inside");
	CHECK(see_f32_scaled(bits_of(2147484.0f), SEE_MILLI_Q16) == 0x7fffffff, "just outside");

	/* against the host's arithmetic, every exponent and many mantissas: at most one thousandth off (the scale's own rounding) */
	srand(12345);
	for (int i = 0; i < 200000; i++) {
		uint32_t bits = ((uint32_t)rand() << 16) ^ (uint32_t)rand();
		float f;
		double want;
		int32_t got;

		if (((bits >> 23) & 0xff) == 0xff || ((bits >> 23) & 0xff) == 0) {
			continue;
		}
		memcpy(&f, &bits, 4);
		want = (double)f * 1000.0;
		got = see_f32_scaled(bits, SEE_MILLI_Q16);
		if (want >= 2147483647.0) {
			CHECK(got == 0x7fffffff, "%g saturates (got %d)", f, got);
		} else if (want <= -2147483648.0) {
			CHECK(got == (int32_t)0x80000000u, "%g saturates (got %d)", f, got);
		} else {
			CHECK(llabs((long long)got - rounded(want)) <= 1, "%g x 1000: wanted %lld, got %d", f, rounded(want), got);
		}
		want = (double)f * 101.97162129;
		got = see_f32_scaled(bits, SEE_MG_PER_MS2_Q16);
		if (want < 2147483000.0 && want > -2147483000.0) {
			CHECK(llabs((long long)got - rounded(want)) <= 1 + (long long)((want < 0 ? -want : want) / 1e6),
			    "%g x 101.97: wanted %lld, got %d", f, rounded(want), got);
		}
	}

	/* a whole number's float, for the rate */
	CHECK(see_f32_of(50) == 0x42480000u, "50 Hz is 0x42480000: %#x", see_f32_of(50));
	CHECK(see_f32_of(0) == 0 && see_f32_of(1) == 0x3f800000u && see_f32_of(400) == bits_of(400.0f), "0, 1, 400");
	for (uint32_t n = 0; n <= 70000; n++) {
		CHECK(see_f32_of(n) == bits_of((float)n), "%u", n);
	}
	CHECK(see_f32_of(0x1000000u) == bits_of(16777216.0f) && see_f32_of(0xffffffffu) == bits_of(16777216.0f), "held at 2^24");

	/* the text */
	{
		char s[16];

		CHECK(strcmp(see_milli_str(s, sizeof(s), -9807), "-9.807") == 0, "-9.807: %s", s);
		CHECK(strcmp(see_milli_str(s, sizeof(s), 5), "0.005") == 0, "0.005: %s", s);
		CHECK(strcmp(see_milli_str(s, sizeof(s), (int32_t)0x80000000u), "-2147483.648") == 0, "the smallest: %s", s);
	}
}

/* ---- what we send ----------------------------------------------------------------------------- */

static void
requests(void)
{
	uint8_t out[160];
	uint32_t n;

	/* the lookup of "accel": the plan's worked bytes (QMI header, TLV 1 with its count, the protobuf) */
	n = see_build_suid_request(out, sizeof(out), 1, "accel");
	same_bytes(out, n,
	    "00""0100""2000""3100"                      /* request, transaction 1, message 0x20, 49 bytes of TLVs */
	    "01""2e00""2c00"                            /* TLV 1: 46 bytes: a count of 44 and the protobuf */
	    "0a12""09abababababababab""11abababababababab"
	    "1500020000"                                /* msg_id 512 */
	    "1a04""08011000"                            /* susp_config */
	    "220b""1209""0a05""616363656c""1001",       /* request.payload = suid_req { "accel"; register_updates } */
	    "the lookup of accel");

	/* the configuration, 50 Hz, the accelerometer's (made-up) SUID 0x1122334455667788 / 0x99aabbccddeeff00 */
	n = see_build_config_request(out, sizeof(out), 0x0203, 0x1122334455667788ull, 0x99aabbccddeeff00ull, see_f32_of(50), 0);
	same_bytes(out, n,
	    "00""0302""2000""3100"
	    "01""2e00""2c00"
	    "0a12""09""8877665544332211""11""00ffeeddccbbaa99"
	    "1501020000"                                /* msg_id 513 */
	    "1a04""08011000"
	    "220b""0a02""0800""1205""0d00004842",       /* batching { 0 }, payload = sample_rate 50.0 */
	    "the configuration");

	/* it all has to fit: a buffer too small gives nothing, not a part */
	for (uint32_t cap = 0; cap < 56; cap++) {
		CHECK(see_build_suid_request(out, cap, 1, "accel") == 0, "a buffer of %u bytes", cap);
	}
	CHECK(see_build_suid_request(out, sizeof(out), 1, "") == 0, "no type");
	CHECK(see_build_suid_request(out, sizeof(out), 1, "a_type_that_is_much_too_long_for_this") == 0, "a long type");
	CHECK(see_build_suid_request(out, 8, 1, "accel") == 0, "eight bytes");
	CHECK(see_qmi_request(out, sizeof(out), 1, out, 1001) == 0 && see_qmi_request(out, sizeof(out), 1, out, 0) == 0, "payload size");
}

/* ---- what comes back -------------------------------------------------------------------------- */

static uint8_t big[2048];

/* an event message of one SUID with the given events (each {msg_id, timestamp, payload}) */
struct ev {
	uint32_t msg_id;
	uint64_t timestamp;
	const uint8_t *payload;
	uint32_t size;
};

static uint32_t
event_message(uint8_t *out, uint32_t cap, uint64_t lo, uint64_t hi, const struct ev *events, unsigned count, bool unknown_field)
{
	struct see_w w = { out, cap, 0, false };
	uint8_t suid[18];
	struct see_w s = { suid, sizeof(suid), 0, false };

	see_w_fixed(&s, 1, lo, 8);
	see_w_fixed(&s, 2, hi, 8);
	see_w_len(&w, 1, suid, s.len);
	if (unknown_field) {
		see_w_varfield(&w, 9, 123456789);               /* an unknown varint */
	}
	for (unsigned i = 0; i < count; i++) {
		uint8_t one[400];
		struct see_w e = { one, sizeof(one), 0, false };

		see_w_fixed(&e, 1, events[i].msg_id, 4);
		see_w_fixed(&e, 2, events[i].timestamp, 8);
		see_w_len(&e, 3, events[i].payload, events[i].size);
		see_w_len(&w, 2, one, e.len);
	}
	return w.over ? 0 : w.len;
}

/* sns_std_sensor_event with three floats, packed (as one field) or one by one, and a status */
static uint32_t
sample_payload(uint8_t *out, uint32_t cap, float x, float y, float z, bool packed, int status)
{
	struct see_w w = { out, cap, 0, false };
	uint32_t bits[3] = { bits_of(x), bits_of(y), bits_of(z) };

	if (packed) {
		uint8_t raw[12];

		for (int i = 0; i < 12; i++) {
			raw[i] = (uint8_t)(bits[i / 4] >> (8 * (i % 4)));
		}
		see_w_len(&w, 1, raw, 12);
	} else {
		for (int i = 0; i < 3; i++) {
			see_w_fixed(&w, 1, bits[i], 4);
		}
	}
	see_w_varfield(&w, 2, (uint64_t)status);
	return w.len;
}

static uint32_t
indication(uint8_t *out, uint32_t cap, const uint8_t *protobuf, uint32_t length)
{
	uint32_t at = 0;

	out[at++] = 4;
	out[at++] = 0, out[at++] = 0;
	out[at++] = SEE_QMI_REPORT_IND, out[at++] = 0;
	out[at++] = (uint8_t)(3 + 8 + 3 + 2 + length), out[at++] = (uint8_t)((3 + 8 + 3 + 2 + length) >> 8);
	out[at++] = 1, out[at++] = 8, out[at++] = 0;                    /* the client id */
	memset(out + at, 0x42, 8);
	at += 8;
	out[at++] = 2, out[at++] = (uint8_t)(2 + length), out[at++] = (uint8_t)((2 + length) >> 8);
	out[at++] = (uint8_t)length, out[at++] = (uint8_t)(length >> 8);
	if (at + length > cap) {
		return 0;
	}
	memcpy(out + at, protobuf, length);
	return at + length;
}

static void
parsing(void)
{
	uint8_t payload[2][64], message[600];
	struct ev events[3];
	struct see_events parsed;
	struct see_sample sample;
	uint32_t n, m;

	events[0] = (struct ev){ SEE_MSG_SENSOR_EVENT, 1000, payload[0], sample_payload(payload[0], 64, 0.5f, -1.5f, 9.80665f, true, 3) };
	events[1] = (struct ev){ SEE_MSG_SENSOR_EVENT, 2000, payload[1], sample_payload(payload[1], 64, 1.0f, 2.0f, 3.0f, false, 2) };
	events[2] = (struct ev){ 1026, 3000, payload[0], 0 };
	n = event_message(message, sizeof(message), 0x1111, 0x2222, events, 3, true);
	CHECK(n != 0, "built");
	see_parse_events(message, n, &parsed);
	CHECK(!parsed.bad && parsed.has_suid && parsed.suid_low == 0x1111 && parsed.suid_high == 0x2222 && parsed.count == 3 &&
	    parsed.dropped == 0, "the message as it was: bad %d suid %d count %u", parsed.bad, parsed.has_suid, parsed.count);
	CHECK(parsed.event[0].msg_id == 1025 && parsed.event[0].timestamp == 1000 && parsed.event[1].timestamp == 2000 &&
	    parsed.event[2].msg_id == 1026 && parsed.event[2].size == 0, "the events");
	CHECK(see_parse_sample(parsed.event[0].payload, parsed.event[0].size, &sample) && sample.count == 3 && sample.status == 3 &&
	    sample.bits[0] == bits_of(0.5f) && sample.bits[1] == bits_of(-1.5f) && sample.bits[2] == bits_of(9.80665f),
	    "packed floats: count %u status %d", sample.count, sample.status);
	CHECK(see_parse_sample(parsed.event[1].payload, parsed.event[1].size, &sample) && sample.count == 3 && sample.status == 2 &&
	    sample.bits[2] == bits_of(3.0f), "floats one by one");

	/* every cut of the message: no crash, and what is in is what was there; and no event reaches past the bytes */
	for (m = 0; m < n; m++) {
		see_parse_events(message, m, &parsed);
		for (uint32_t i = 0; i < parsed.count; i++) {
			CHECK(parsed.event[i].size == 0 || (parsed.event[i].payload >= message && parsed.event[i].payload + parsed.event[i].size <=
			    message + m), "an event's payload inside the %u bytes", m);
		}
		CHECK(m >= n || parsed.bad || parsed.count < 3 || m + 1 >= n, "a cut message at %u of %u is known to be cut", m, n);
	}

	/* more events than it keeps */
	{
		struct ev many[SEE_EVENTS_MAX + 4];

		for (unsigned i = 0; i < SEE_EVENTS_MAX + 4; i++) {
			many[i] = (struct ev){ 1025, i, payload[1], 4 };
		}
		n = event_message(big, sizeof(big), 1, 2, many, SEE_EVENTS_MAX + 4, false);
		see_parse_events(big, n, &parsed);
		CHECK(parsed.count == SEE_EVENTS_MAX && parsed.dropped == 4 && !parsed.bad, "%u kept, %u let go of", parsed.count, parsed.dropped);
	}

	/* a float field that is not a whole number of floats, a varint that never ends, a field of a type there is not */
	{
		static const uint8_t cut_float[] = { 0x0d, 0, 0 };
		static const uint8_t endless[] = { 0x10, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01 };
		static const uint8_t group[] = { 0x0b, 0x0c };
		static const uint8_t length_past[] = { 0x0a, 0x7f, 1, 2, 3 };
		static const uint8_t packed_odd[] = { 0x0a, 0x06, 1, 0, 0, 0, 2, 0 };

		CHECK(!see_parse_sample(cut_float, sizeof(cut_float), &sample) && sample.count == 0, "a float cut short");
		CHECK(!see_parse_sample(endless, sizeof(endless), &sample), "a varint of twelve bytes");
		CHECK(!see_parse_sample(group, sizeof(group), &sample), "a group");
		CHECK(!see_parse_sample(length_past, sizeof(length_past), &sample), "a length past the end");
		CHECK(see_parse_sample(packed_odd, sizeof(packed_odd), &sample) && sample.count == 1, "a packed run with two bytes over: one float");
	}

	/* more floats than it keeps: counted, not kept */
	{
		uint8_t raw[40 * 4];
		struct see_w w = { raw, sizeof(raw), 0, false };

		for (int i = 0; i < 20; i++) {
			see_w_fixed(&w, 1, bits_of((float)i), 4);
		}
		CHECK(see_parse_sample(raw, w.len, &sample) && sample.count == 20 && sample.bits[SEE_FLOATS_MAX - 1] == bits_of(7.0f),
		    "20 floats: %u", sample.count);
	}

	/* the SUID event */
	{
		uint8_t raw[120], suid[18];
		struct see_w w = { raw, sizeof(raw), 0, false }, s = { suid, sizeof(suid), 0, false };
		struct see_suid_event e;

		see_w_len(&w, 1, "gyro", 4);
		for (uint64_t i = 1; i <= 6; i++) {
			s.len = 0;
			see_w_fixed(&s, 1, i, 8);
			see_w_fixed(&s, 2, i << 32, 8);
			see_w_len(&w, 2, suid, s.len);
		}
		CHECK(see_parse_suid_event(raw, w.len, &e) && strcmp(e.data_type, "gyro") == 0 && e.count == SEE_SUIDS_MAX &&
		    e.low[0] == 1 && e.high[0] == 1ull << 32 && e.low[3] == 4, "four of six kept");
		memset(raw, 'x', sizeof(raw));
		raw[0] = 0x0a;
		raw[1] = 119;
		CHECK(!see_parse_suid_event(raw, sizeof(raw), &e), "a string that is not what it says");
		raw[0] = 0x0a;
		raw[1] = 40;
		raw[2] = 0x01;                          /* an unprintable byte and a long name */
		CHECK(see_parse_suid_event(raw, sizeof(raw), &e) && strlen(e.data_type) == 31 && e.data_type[0] == '?', "a name cut at 31 and made printable");
	}
}

static void
qmi(void)
{
	static const uint8_t message[] = { 4, 7, 0, 0x21, 0, 16, 0, 0x10, 2, 0, 9, 9, 0x01, 8, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
	struct see_qmi q;
	const uint8_t *value;
	uint16_t size;

	CHECK(see_qmi_parse(message, sizeof(message), &q) && q.type == 4 && q.transaction == 7 && q.message == 0x21 && q.length == 16,
	    "the header");
	CHECK(see_qmi_tlv(&q, 0x01, &value, &size) && size == 8 && value[0] == 1, "the second TLV");
	CHECK(see_qmi_tlv(&q, 0x10, &value, &size) && size == 2, "the first");
	CHECK(!see_qmi_tlv(&q, 0x02, &value, &size), "none of that type");
	CHECK(!see_qmi_parse(message, 6, &q), "less than a header");
	CHECK(!see_qmi_parse(message, sizeof(message) - 1, &q), "a length past what arrived");
	/* a TLV that says more than the message has */
	{
		uint8_t cut[sizeof(message)];

		memcpy(cut, message, sizeof(message));
		cut[13] = 200;
		see_qmi_parse(cut, sizeof(cut), &q);
		CHECK(!see_qmi_tlv(&q, 0x01, &value, &size) && see_qmi_tlv(&q, 0x10, &value, &size), "the cut one is not found, the one before it is");
		cut[9] = 0;
		cut[8] = 0xff;
		see_qmi_parse(cut, sizeof(cut), &q);
		CHECK(!see_qmi_tlv(&q, 0x01, &value, &size), "a length that would wrap");
	}
}

/* ---- the client ------------------------------------------------------------------------------- */

static struct {
	uint8_t data[64][160];
	uint32_t length[64], node[64], port[64];
	unsigned count;
	int fail_after;                 /* -1: never; else the number of sends that work */
} sent;

static int
fake_send(void *context, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length)
{
	(void)context;
	if (sent.fail_after >= 0 && (int)sent.count >= sent.fail_after) {
		return 107;
	}
	if (sent.count < 64 && length <= 160) {
		memcpy(sent.data[sent.count], data, length);
		sent.length[sent.count] = length;
		sent.node[sent.count] = node;
		sent.port[sent.count] = port;
	}
	sent.count++;
	return 0;
}

/* the request n as the service would take it apart: the message id of its client request, and the data type or SUID */
static bool
request_is(unsigned n, uint32_t msg_id, uint64_t suid_lo)
{
	struct see_qmi q;
	const uint8_t *value;
	uint16_t size;
	struct see_pb r;
	struct see_field f;
	bool ok = false;

	if (!see_qmi_parse(sent.data[n], sent.length[n], &q) || q.message != 0x20 || !see_qmi_tlv(&q, 0x01, &value, &size)) {
		return false;
	}
	see_pb_open(&r, value + 2, (uint32_t)size - 2);
	while (see_pb_next(&r, &f)) {
		if (f.number == 2 && f.wire == 5 && f.value == msg_id) {
			ok = true;
		}
		if (f.number == 1 && f.wire == 2) {
			uint64_t lo = 0, hi = 0;

			ok = ok && (suid_lo == 0 || (see_pb_suid(f.data, f.size, &lo, &hi) && lo == suid_lo));
		}
	}
	return ok;
}

/* a response to request n: result and error */
static uint32_t
response(uint8_t *out, uint16_t transaction, uint16_t result, uint16_t error)
{
	uint8_t m[] = { 2, (uint8_t)transaction, (uint8_t)(transaction >> 8), 0x20, 0, 7, 0, 0x02, 4, 0, (uint8_t)result,
		(uint8_t)(result >> 8), (uint8_t)error, (uint8_t)(error >> 8) };

	memcpy(out, m, sizeof(m));
	return sizeof(m);
}

/* the SUID sensor's event for a type: one SUID (lo, hi), or none */
static uint32_t
suid_event_datagram(uint8_t *out, uint32_t cap, const char *type, bool has, uint64_t lo, uint64_t hi)
{
	uint8_t body[100], suid[18], ev[200];
	struct see_w b = { body, sizeof(body), 0, false }, s = { suid, sizeof(suid), 0, false };
	struct ev e;
	uint32_t n;

	see_w_len(&b, 1, type, (uint32_t)strlen(type));
	if (has) {
		see_w_fixed(&s, 1, lo, 8);
		see_w_fixed(&s, 2, hi, 8);
		see_w_len(&b, 2, suid, s.len);
	}
	e = (struct ev){ SEE_MSG_SUID_EVENT, 77, body, b.len };
	n = event_message(ev, sizeof(ev), SEE_SUID_LOW, SEE_SUID_HIGH, &e, 1, false);
	return indication(out, cap, ev, n);
}

static uint32_t
sample_datagram(uint8_t *out, uint32_t cap, uint64_t lo, uint64_t hi, float x, float y, float z)
{
	uint8_t body[64], ev[200];
	struct ev e;
	uint32_t n = sample_payload(body, sizeof(body), x, y, z, true, 3);

	e = (struct ev){ SEE_MSG_SENSOR_EVENT, 123456, body, n };
	n = event_message(ev, sizeof(ev), lo, hi, &e, 1, false);
	return indication(out, cap, ev, n);
}

static struct see_client client;

static void
begin(uint32_t level, uint32_t lookup, uint32_t stream)
{
	memset(&sent, 0, sizeof(sent));
	sent.fail_after = -1;
	see_init(&client, level, 50, lookup, stream, 3, 5, fake_send, NULL);
}

static void
level_off(void)
{
	uint8_t d[200];

	begin(0, 0xffff, 3);
	CHECK(client.state == SEE_OFF, "off");
	see_server_up(&client, 5, 14, 1000);
	see_input(&client, 1000, d, suid_event_datagram(d, sizeof(d), "accel", true, 1, 2));
	CHECK(sent.count == 0 && client.datagrams == 0 && !see_stop(&client), "nothing happens, nothing is sent");
}

static void
level_one(void)
{
	uint8_t d[200];

	begin(1, 0x3f, 3);
	CHECK(client.stream_mask == 0 && client.lookup_mask == 0x3f, "level 1 streams nothing");
	see_input(&client, 10, d, suid_event_datagram(d, sizeof(d), "accel", true, 1, 2));
	CHECK(client.datagrams == 0, "what comes before the service is up is let go of");
	see_server_up(&client, 5, 14, 1000);
	CHECK(sent.count == 6 && client.state == SEE_RUNNING, "six lookups: %u", sent.count);
	for (unsigned i = 0; i < 6; i++) {
		CHECK(sent.node[i] == 5 && sent.port[i] == 14 && request_is(i, SEE_MSG_SUID_REQ, SEE_SUID_LOW), "lookup %u", i);
	}
	see_server_up(&client, 5, 14, 1001);
	CHECK(sent.count == 6, "a second NEW_SERVER does not ask again");
	see_input(&client, 2000, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x11, 0x22));
	see_input(&client, 2000, d, suid_event_datagram(d, sizeof(d), "gyro", true, 0x33, 0x44));
	CHECK(sent.count == 6 && client.slot[0].have && client.slot[1].have && !client.slot[0].configured, "known, not configured");
	CHECK(!see_stop(&client), "nothing was streamed: no DEL_CLIENT");
	see_input(&client, 3000, d, suid_event_datagram(d, sizeof(d), "gyro", true, 0x33, 0x44));
	CHECK(client.datagrams == 2, "after the stop, nothing is taken");
	see_server_up(&client, 5, 14, 1001);
	CHECK(sent.count == 6, "or sent");
}

static void
level_two(void)
{
	uint8_t d[200];

	begin(2, 0xffff, SEE_ACCEL | SEE_GYRO);
	see_server_up(&client, 5, 14, 1000);
	CHECK(sent.count == 16, "all sixteen types asked for: %u", sent.count);
	see_input(&client, 1100, d, response(d, client.slot[0].transaction, 0, 0));
	CHECK(client.slot[0].answered, "a response is matched to its request");
	see_input(&client, 1200, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x11, 0x22));
	CHECK(sent.count == 17 && request_is(16, SEE_MSG_SENSOR_CONFIG, 0x11) && client.slot[0].configured && client.streaming,
	    "the accelerometer is configured with its SUID");
	see_input(&client, 1200, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x11, 0x22));
	CHECK(sent.count == 17, "the same SUID again (a re-registration) is not configured twice");
	see_input(&client, 1300, d, suid_event_datagram(d, sizeof(d), "mag", true, 0x55, 0x66));
	CHECK(sent.count == 17 && client.slot[2].have, "a magnetometer is known, not streamed");
	see_input(&client, 1300, d, suid_event_datagram(d, sizeof(d), "ambient_light", false, 0, 0));
	CHECK(!client.slot[3].have, "a type with no sensor");
	see_input(&client, 1300, d, suid_event_datagram(d, sizeof(d), "no_such_type", true, 1, 1));
	CHECK(client.other_data_types == 1, "a type that is not in the table");
	see_input(&client, 1400, d, suid_event_datagram(d, sizeof(d), "gyro", true, 0x33, 0x44));
	CHECK(sent.count == 18 && request_is(17, SEE_MSG_SENSOR_CONFIG, 0x33), "the gyroscope too");

	/* events: the first three of each shown, a statistic a second, the last sample kept */
	see_input(&client, 1500000, d, sample_datagram(d, sizeof(d), 0x11, 0x22, 0.0f, 0.0f, 9.80665f));
	CHECK(client.slot[0].events == 1 && client.slot[0].last.count == 3 &&
	    see_f32_scaled(client.slot[0].last.bits[2], SEE_MG_PER_MS2_Q16) == 1000, "face up: 1000 milli-g");
	for (int i = 0; i < 10; i++) {
		see_input(&client, 1500000 + 20000u * (uint32_t)i, d, sample_datagram(d, sizeof(d), 0x11, 0x22, 0.0f, 0.0f, 9.80665f));
	}
	see_input(&client, 2600000, d, sample_datagram(d, sizeof(d), 0x33, 0x44, 0.1f, 0.2f, 0.3f));
	CHECK(client.slot[0].events == 11 && client.slot[1].events == 1 && client.stats_done == 1, "counts and one statistic (%u)", client.stats_done);
	CHECK(client.slot[0].logged == 3, "only the first three are shown: %u", client.slot[0].logged);
	/* a sample of a SUID nobody asked for, and a message that is not an event */
	see_input(&client, 2700000, d, sample_datagram(d, sizeof(d), 0x99, 0x99, 1.0f, 1.0f, 1.0f));
	CHECK(client.unknown_shown >= 1, "shown as unknown");
	see_input(&client, 2700000, d, indication(d, sizeof(d), (const uint8_t *)"\xff\xff\xff", 3) );
	CHECK(client.bad >= 1, "a payload that is not protobuf is counted");
	/* the service goes, and comes back */
	see_server_down(&client);
	CHECK(client.state == SEE_WAITING && !client.slot[0].have && !client.streaming, "waiting again");
	see_input(&client, 2800000, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x11, 0x22));
	CHECK(sent.count == 18, "nothing is taken while it is gone");
	see_server_up(&client, 5, 20, 2900000);
	CHECK(sent.count == 34 && sent.port[18] == 20, "asked again, at its new port");
	see_input(&client, 3000000, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x77, 0x88));
	CHECK(sent.count == 35 && request_is(34, SEE_MSG_SENSOR_CONFIG, 0x77), "configured again, with the new SUID");
	CHECK(see_stop(&client), "a streamed sensor: the DEL_CLIENT is due");
	CHECK(!see_stop(&client), "and only once");
}

/* 1022, a calibration: said with its sensor's name, and never taken for a sample (first 16 bytes: logs of the davinci) */
static void
calibration(void)
{
	uint8_t body[54] = { 0x0a, 0x0c, 0xc3, 0x64, 0xaa, 0xba, 0x53, 0x3d, 0x19, 0x3c, 0x0b, 0xd3, 0xf7, 0xbb, 0x1a, 0x24, [52] = 0x20, 3 };
	uint8_t d[400], ev[200];
	struct ev e = { SEE_MSG_CAL_EVENT, 5, body, sizeof(body) };
	uint32_t n;

	begin(2, 0x3ffff, SEE_MAG_CAL);
	see_server_up(&client, 5, 14, 1000);
	see_input(&client, 1300, d, suid_event_datagram(d, sizeof(d), "mag_cal", true, 0x55, 0x66));
	n = event_message(ev, sizeof(ev), 0x55, 0x66, &e, 1, false);
	see_input(&client, 1400, d, indication(d, sizeof(d), ev, n));
	CHECK(client.calibrations_shown == 1 && client.unknown_shown == 0 && client.slot[16].events == 0, "said, not a sample");
	n = event_message(ev, sizeof(ev), 0x99, 0x99, &e, 1, false);
	for (int i = 0; i < 100; i++) {
		see_input(&client, 1500, d, indication(d, sizeof(d), ev, n));
	}
	CHECK(client.calibrations_shown == SEE_CALIBRATIONS_SHOWN, "not without end: %u", client.calibrations_shown);
}

static void
send_failures(void)
{
	uint8_t d[200];

	begin(2, 0xffff, 3);
	sent.fail_after = 4;
	see_server_up(&client, 5, 14, 1000);
	CHECK(sent.count == 4 && client.send_failed == 1, "the first refusal ends the asking: %u sent, %u refused", sent.count,
	    client.send_failed);
	sent.fail_after = 4;
	see_input(&client, 1100, d, suid_event_datagram(d, sizeof(d), "accel", true, 0x11, 0x22));
	CHECK(!client.slot[0].configured && !client.streaming, "a configuration that did not go is not taken for one that did");
	CHECK(!see_stop(&client), "nothing streamed, nothing to take down");
}

/* ---- the DSP's bytes, whatever they are ---------------------------------------------------------- */

static void
fuzz(void)
{
	uint8_t good[3][200], junk[300];
	uint32_t length[3];

	srand(777);
	begin(2, 0xffff, 3);
	see_server_up(&client, 5, 14, 1000);
	length[0] = suid_event_datagram(good[0], sizeof(good[0]), "accel", true, 0x11, 0x22);
	length[1] = sample_datagram(good[1], sizeof(good[1]), 0x11, 0x22, 1.0f, 2.0f, 3.0f);
	length[2] = response(good[2], 1, 0, 0);
	for (int round = 0; round < 3000; round++) {
		for (int k = 0; k < 3; k++) {
			uint32_t n = (uint32_t)rand() % (length[k] + 1);

			memcpy(junk, good[k], length[k]);
			if (round % 2) {                            /* a byte or two changed */
				junk[(uint32_t)rand() % length[k]] = (uint8_t)rand();
				junk[(uint32_t)rand() % length[k]] = (uint8_t)rand();
				n = length[k];
			}
			see_input(&client, 2000000u + (uint32_t)round * 1000u, junk, n);
		}
		for (uint32_t i = 0; i < sizeof(junk); i++) {
			junk[i] = (uint8_t)rand();
		}
		junk[0] = 4;
		junk[3] = SEE_QMI_REPORT_IND;
		junk[4] = 0;
		junk[5] = (uint8_t)(rand() % 200);
		junk[6] = 0;
		see_input(&client, 3000000u + (uint32_t)round, junk, (uint32_t)rand() % sizeof(junk));
		see_input(&client, 3000000u + (uint32_t)round, junk, 0);
	}
	CHECK(client.sent < 100000, "nothing sent without end");
	see_stop(&client);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "floats", floats }, { "requests", requests }, { "parsing", parsing }, { "qmi", qmi }, { "level_off", level_off },
		{ "level_one", level_one }, { "level_two", level_two }, { "calibration", calibration }, { "send_failures", send_failures }, { "fuzz", fuzz },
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
