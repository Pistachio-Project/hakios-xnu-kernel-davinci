/*
 * The DSP's sensors as drivers/board/adsp.c carries them (boot-arg adsp_see): the link's thread up and "IPCRTR" open as in
 * workbench/adsp_driver_test.c (whose scenes this one stands on: it is compiled in, with its own main left out), the service
 * 400 announced by the DSP's router, and then every datagram on our port 0x102 -- what we ask, what the DSP's answers do, what
 * the end of the run says to it. The messages' own parts are tested in sensors_see_test.c.
 *
 *   sensors_see_link_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#define main adsp_driver_test_main
#include "adsp_driver_test.c"
#undef main
#include "board/sensors_see.h"

/* the DSP's NEW_SERVER or DEL_SERVER for a service, from its node to the control port */
static void
dsp_service(uint32_t type, uint32_t service, uint32_t node, uint32_t port)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} told = { { 1, type, 5, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL },
		{ type, { service, 1, node, port } } };

	dsp_sends(5, 1, &told, sizeof(told));
}

/* the pieces of an indication carrying an event message, as the DSP's service builds them */
static uint32_t
event_datagram(uint8_t *out, uint32_t cap, uint32_t msg_id, uint64_t suid_low, uint64_t suid_high, const uint8_t *payload,
    uint32_t size)
{
	uint8_t suid[18], one[120], events[160], tlv[8];
	struct see_w s = { suid, sizeof(suid), 0, false }, e = { one, sizeof(one), 0, false }, w = { events, sizeof(events), 0, false };
	uint32_t at = 0;

	see_w_fixed(&s, 1, suid_low, 8);
	see_w_fixed(&s, 2, suid_high, 8);
	see_w_len(&w, 1, suid, s.len);
	see_w_fixed(&e, 1, msg_id, 4);
	see_w_fixed(&e, 2, 987654, 8);
	see_w_len(&e, 3, payload, size);
	see_w_len(&w, 2, one, e.len);
	(void)tlv;
	out[at++] = 4, out[at++] = 0, out[at++] = 0, out[at++] = SEE_QMI_REPORT_IND, out[at++] = 0;
	out[at++] = (uint8_t)(3 + 8 + 3 + 2 + w.len), out[at++] = (uint8_t)((3 + 8 + 3 + 2 + w.len) >> 8);
	out[at++] = 1, out[at++] = 8, out[at++] = 0;
	memset(out + at, 0x42, 8);
	at += 8;
	out[at++] = 2, out[at++] = (uint8_t)(2 + w.len), out[at++] = (uint8_t)((2 + w.len) >> 8);
	out[at++] = (uint8_t)w.len, out[at++] = (uint8_t)(w.len >> 8);
	if (w.over || at + w.len > cap) {
		return 0;
	}
	memcpy(out + at, events, w.len);
	return at + w.len;
}

static uint32_t
suid_datagram(uint8_t *out, uint32_t cap, const char *type, uint64_t low, uint64_t high)
{
	uint8_t body[80], suid[18];
	struct see_w b = { body, sizeof(body), 0, false }, s = { suid, sizeof(suid), 0, false };

	see_w_len(&b, 1, type, (uint32_t)strlen(type));
	see_w_fixed(&s, 1, low, 8);
	see_w_fixed(&s, 2, high, 8);
	see_w_len(&b, 2, suid, s.len);
	return event_datagram(out, cap, SEE_MSG_SUID_EVENT, SEE_SUID_LOW, SEE_SUID_HIGH, body, b.len);
}

static uint32_t
sample_datagram(uint8_t *out, uint32_t cap, uint64_t low, uint64_t high, float z)
{
	uint8_t body[40];
	struct see_w w = { body, sizeof(body), 0, false };
	uint32_t bits;

	memcpy(&bits, &z, 4);
	see_w_fixed(&w, 1, 0, 4);
	see_w_fixed(&w, 1, 0, 4);
	see_w_fixed(&w, 1, bits, 4);
	see_w_varfield(&w, 2, 3);
	return event_datagram(out, cap, SEE_MSG_SENSOR_EVENT, low, high, body, w.len);
}

/* a sample of three floats, the way the DSP sends a vector (accelerometer in m/s2, gyroscope in rad/s) */
static uint32_t
vector_datagram(uint8_t *out, uint32_t cap, uint64_t low, uint64_t high, float x, float y, float z)
{
	uint8_t body[40];
	struct see_w w = { body, sizeof(body), 0, false };
	uint32_t bits[3];

	memcpy(&bits[0], &x, 4);
	memcpy(&bits[1], &y, 4);
	memcpy(&bits[2], &z, 4);
	for (unsigned i = 0; i < 3; i++) {
		see_w_fixed(&w, 1, bits[i], 4);
	}
	see_w_varfield(&w, 2, 3);
	return event_datagram(out, cap, SEE_MSG_SENSOR_EVENT, low, high, body, w.len);
}

/* the link up as services_link() has it, a client with the types and streams of the scenario */
static void
see_link(thread_t *thread, uint32_t level, uint32_t types, uint32_t stream)
{
	fix.see = level;
	fix.see_rate = 50;
	fix.see_types = types;
	fix.see_stream = stream;
	fix.see_env = 0;
	fix.see_log = 3;
	fix.see_stats = 5;
	services_link(thread);
	adsp_see_prepare();             /* (step_link does it) */
}

/* the n-th thing we said as a datagram of ours from port 0x102: its QMI message */
static bool
said_see(unsigned n, uint32_t *to_node, uint32_t *to_port, struct see_qmi *q, const uint8_t **value, uint16_t *size)
{
	struct qrtr_header header;
	uint32_t length;
	const uint8_t *body = qrtr_said(n, &header, &length);

	if (body == NULL || header.type != QRTR_DATA || header.from_port != QRTR_PORT_SEE || header.from_node != QRTR_US) {
		return false;
	}
	*to_node = header.to_node;
	*to_port = header.to_port;
	return see_qmi_parse(body, length, q) && see_qmi_tlv(q, 0x01, value, size);
}

static void
off_by_default(void)
{
	thread_t thread;
	uint8_t d[160];

	services_link(&thread);
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 1, 2));
	usleep(150000);
	we_said(1);
	CHECK(sent_count == 0, "nothing is said: %u", sent_count);
	CHECK(logged("nobody here listens there") && !logged("adsp: see:"), "and nobody listens on our port: %s", log_text);
	link_stop();
}

static void
lookups_and_streams(void)
{
	thread_t thread;
	uint8_t d[160];
	struct see_qmi q;
	const uint8_t *value;
	uint16_t size;
	uint32_t node, port;
	struct qrtr_header header;
	uint32_t length;
	const uint8_t *body;

	see_link(&thread, 2, SEE_ACCEL | SEE_GYRO, SEE_ACCEL | SEE_GYRO);
	dsp_service(QRTR_NEW_SERVER, 769, 5, 15);               /* another service: not ours to look at */
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	we_said(2);
	CHECK(sent_count == 2, "two lookups (accel, gyro): %u", sent_count);
	CHECK(said_see(0, &node, &port, &q, &value, &size) && node == 5 && port == 14 && q.type == 0 && q.message == 0x20,
	    "the first, to the service's node and port, from port 0x102");
	CHECK(logged("THE SENSORS' SERVICE (400) IS THERE at node 5 port 14"), "logged: %s", log_text);

	/* the answer to the lookup of accel: its SUID; the configuration follows */
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 0x1111, 0x2222));
	we_said(3);
	CHECK(sent_count == 3 && said_see(2, &node, &port, &q, &value, &size) && port == 14, "the accelerometer is configured");
	if (sent_count >= 3) {
		struct see_pb r;
		struct see_field f;
		bool found = false;

		see_pb_open(&r, value + 2, (uint32_t)size - 2);
		while (see_pb_next(&r, &f)) {
			found |= f.number == 2 && f.wire == 5 && f.value == SEE_MSG_SENSOR_CONFIG;
		}
		CHECK(found, "the message is the sensor config (513)");
	}
	CHECK(logged("SENSOR \"accel\": SUID 0000000000002222" "0000000000001111"), "the SUID is in the log: %s", log_text);

	/* events: shown, counted */
	dsp_datagram(14, QRTR_PORT_SEE, d, sample_datagram(d, sizeof(d), 0x1111, 0x2222, 9.80665f));
	WAIT_FOR(logged("accel #1 ts 987654"), 2000);
	CHECK(logged("accel #1 ts 987654: 3 values 0.000 0.000 9.807 m/s2 (status 3), milli-g 0 0 1000"), "face up in the log, in whole milli-g: %s",
	    log_text);
	CHECK(see.slot[0].events == 1, "counted");

	/* a datagram from another node is not taken */
	{
		uint8_t packet[256] = { 0 };
		struct qrtr_header from_elsewhere = { 1, QRTR_DATA, 9, 14, 0, 0, QRTR_US, QRTR_PORT_SEE };
		uint32_t n = sample_datagram(d, sizeof(d), 0x1111, 0x2222, 1.0f);

		from_elsewhere.size = n;
		memcpy(packet, &from_elsewhere, sizeof(from_elsewhere));
		memcpy(packet + sizeof(from_elsewhere), d, n);
		dsp_sends(5, 1, packet, (uint32_t)sizeof(from_elsewhere) + ((n + 3) & ~3u));
		WAIT_FOR(logged("is not from the service's node"), 2000);
		CHECK(logged("is not from the service's node") && see.slot[0].events == 1, "let go of");
	}

	/* the run's end: the DSP is told the client has gone, once */
	sent_count = 0;
	adsp_see_end(true);
	we_said(1);
	body = qrtr_said(0, &header, &length);
	CHECK(sent_count == 1 && body != NULL && header.type == QRTR_DEL_CLIENT && header.from_port == QRTR_PORT_SEE &&
	    header.to_node == 5 && header.to_port == QRTR_CONTROL && length == sizeof(struct qrtr_control), "DEL_CLIENT to the control port");
	if (body != NULL && length == sizeof(struct qrtr_control)) {
		struct qrtr_control control;

		memcpy(&control, body, sizeof(control));
		CHECK(control.command == QRTR_DEL_CLIENT && control.words[0] == QRTR_US && control.words[1] == QRTR_PORT_SEE,
		    "naming our node and port");
	}
	CHECK(logged("adsp: see: STOPPED:") && logged("accel: SUID known, streamed"), "the summary: %s", log_text);
	adsp_see_end(true);
	we_said(2);
	CHECK(sent_count == 1, "and not twice");
	dsp_datagram(14, QRTR_PORT_SEE, d, sample_datagram(d, sizeof(d), 0x1111, 0x2222, 9.80665f));
	usleep(100000);
	CHECK(see.slot[0].events == 1, "after the end nothing is taken");
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* adsp_see=1 looks up and configures nothing; the service going and coming back is asked again; a client that never streamed sends no DEL_CLIENT */
static void
lookup_only(void)
{
	thread_t thread;
	uint8_t d[160];

	see_link(&thread, 1, 0x7, SEE_ACCEL | SEE_GYRO);
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	we_said(3);
	CHECK(sent_count == 3, "three lookups: %u", sent_count);
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 0x1111, 0x2222));
	WAIT_FOR(see.slot[0].have, 2000);
	we_said(4);
	CHECK(see.slot[0].have && sent_count == 3, "the SUID is known and nothing is configured: %u", sent_count);
	dsp_service(QRTR_DEL_SERVER, SEE_SERVICE, 5, 14);
	WAIT_FOR(see.state == SEE_WAITING, 2000);
	CHECK(see.state == SEE_WAITING && !see.slot[0].have, "the service has gone");
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 20);
	we_said(6);
	CHECK(sent_count == 6, "asked again: %u", sent_count);
	adsp_see_end(true);
	we_said(7);
	CHECK(sent_count == 6, "no stream, no DEL_CLIENT: %u", sent_count);
	link_stop();
}

/* a DSP that has given up: the sends fail at once, nothing waits, the end of the run is quiet */
static void
dsp_given_up(void)
{
	thread_t thread;
	uint8_t d[160];

	see_link(&thread, 2, SEE_ACCEL, SEE_ACCEL);
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	we_said(1);
	CHECK(sent_count == 1, "one lookup");
	lck_mtx_lock(&glink_lock);
	glink.given_up = true;
	lck_mtx_unlock(&glink_lock);
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 0x1111, 0x2222));
	WAIT_FOR(see.slot[0].have, 2000);
	usleep(50000);
	CHECK(see.slot[0].have && !see.slot[0].configured && see.send_failed == 1, "the configuration is refused at once and not counted as sent");
	adsp_see_end(true);
	CHECK(logged("adsp: see: STOPPED:") && !logged("DEL_CLIENT"), "ended without a word to the DSP");
	link_stop();
}

/*
 * adsp_see_hid=1: every accelerometer event reaches the motion state (board/imu.c's hakios_motion_push()) turned onto Darwin's
 * axes, some of them put out, the gyroscope's rates attached; nothing waits; the run's end closes it, once, and the summary is
 * written. A phone face up reads (0, 0, -1000) milli-g.
 */
static void
given_to_darwin(void)
{
	thread_t thread;
	uint8_t d[200];
	uint64_t began;

	fix.see_hid = 1;
	fix.see_hid_ms = 100;
	fix.see_hid_flip = 0;
	see_link(&thread, 2, SEE_ACCEL | SEE_GYRO, SEE_ACCEL | SEE_GYRO);
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 0x1111, 0x2222));
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "gyro", 0x3333, 0x4444));
	WAIT_FOR(see.slot[0].have && see.slot[1].have, 2000);
	CHECK(test_motion.pushed == 0, "nothing given before the first sample");
	dsp_datagram(14, QRTR_PORT_SEE, d, vector_datagram(d, sizeof(d), 0x3333, 0x4444, 0.1f, -0.2f, 0.3f));
	dsp_datagram(14, QRTR_PORT_SEE, d, vector_datagram(d, sizeof(d), 0x1111, 0x2222, 0.0f, 0.0f, 9.80665f));
	WAIT_FOR(test_motion.published == 1, 2000);
	CHECK(test_motion.published == 1 && test_motion.with_rates == 1, "the first is put out with the gyroscope's rates: %u %u",
	    test_motion.published, test_motion.with_rates);
	CHECK(test_motion.mg[0] == 0 && test_motion.mg[1] == 0 && test_motion.mg[2] == -1000, "face up, on Darwin's axes: %d %d %d",
	    test_motion.mg[0], test_motion.mg[1], test_motion.mg[2]);
	CHECK(test_motion.rate[0] == 100 && test_motion.rate[1] == -200 && test_motion.rate[2] == 300, "rates in milli-rad/s: %d %d %d",
	    test_motion.rate[0], test_motion.rate[1], test_motion.rate[2]);
	CHECK(logged("the first sample is given to Darwin (adsp_see_hid=1)"), "said: %s", log_text);
	/* a burst of 30 more, at the speed the host can send them: all reach the state, few are put out (100 ms apart in the client's clock) */
	began = now_us();
	for (unsigned i = 0; i < 30; i++) {
		dsp_datagram(14, QRTR_PORT_SEE, d, vector_datagram(d, sizeof(d), 0x1111, 0x2222, 9.80665f, 0.0f, 0.0f));
	}
	WAIT_FOR(test_motion.pushed == 31, 3000);
	CHECK(test_motion.pushed == 31, "all reach the state: %u", test_motion.pushed);
	CHECK(test_motion.published <= 1 + (now_us() - began) / 100000 + 1, "put out no oftener than every 100 ms: %u in %llu us",
	    test_motion.published, (unsigned long long)(now_us() - began));
	CHECK(test_motion.closed == 0, "still open");
	adsp_see_end(true);
	CHECK(test_motion.closed == 1, "the run's end closes it");
	CHECK(logged("adsp: see: for Darwin: 31 accelerometer events"), "the summary: %s", log_text);
	adsp_see_end(true);
	CHECK(test_motion.closed == 2 || test_motion.closed == 1, "(closing is imu.c's to say once)");
	dsp_datagram(14, QRTR_PORT_SEE, d, vector_datagram(d, sizeof(d), 0x1111, 0x2222, 9.80665f, 0.0f, 0.0f));
	usleep(100000);
	CHECK(test_motion.pushed == 31, "after the end nothing more is given: %u", test_motion.pushed);
	link_stop();
}

/* streaming with adsp_see_hid unset gives Darwin nothing, and no sink is called */
static void
hid_off_by_default(void)
{
	thread_t thread;
	uint8_t d[200];

	fix.see_hid = 0;
	see_link(&thread, 2, SEE_ACCEL, SEE_ACCEL);
	dsp_service(QRTR_NEW_SERVER, SEE_SERVICE, 5, 14);
	dsp_datagram(14, QRTR_PORT_SEE, d, suid_datagram(d, sizeof(d), "accel", 0x1111, 0x2222));
	WAIT_FOR(see.slot[0].have, 2000);
	dsp_datagram(14, QRTR_PORT_SEE, d, vector_datagram(d, sizeof(d), 0x1111, 0x2222, 0.0f, 0.0f, 9.80665f));
	WAIT_FOR(see.slot[0].events == 1, 2000);
	CHECK(see.slot[0].events == 1 && test_motion.pushed == 0, "counted, not given: %u", test_motion.pushed);
	adsp_see_end(true);
	CHECK(test_motion.closed == 0 && !logged("for Darwin"), "and nothing said of Darwin");
	link_stop();
}

/* adsp_see_hid=N is taken only with the accelerometer streamed at adsp_see=2: the boot-args' own check */
static void
hid_needs_the_stream(void)
{
	boot_args = "adsp_see=1 adsp_see_hid=1";
	fixes_read();
	CHECK(fix.see_hid == 0 && logged("adsp_see_hid=1 is not taken"), "adsp_see=1: not taken: %u", fix.see_hid);
	boot_args = "adsp_see=2 adsp_see_stream=2 adsp_see_hid=2";
	fixes_read();
	CHECK(fix.see_hid == 0, "the gyroscope alone: not taken (the orientation is the accelerometer's): %u", fix.see_hid);
	boot_args = "adsp_see=2 adsp_see_hid=9 adsp_see_hid_ms=250 adsp_see_hid_flip=3";
	fixes_read();
	CHECK(fix.see_hid == 2 && fix.see_hid_ms == 250 && fix.see_hid_flip == 3, "taken, clamped to 2: %u %u %u", fix.see_hid, fix.see_hid_ms,
	    fix.see_hid_flip);
	CHECK(logged("given to Darwin (adsp_see_hid=2): at most every 250 ms, flip mask 0x3, and the orientation straight to backboardd"),
	    "said: %s", log_text);
	boot_args = "adsp_see=2";
	fixes_read();
	CHECK(fix.see_hid == 0 && fix.see_hid_ms == 100, "unset: off, 100 ms: %u %u", fix.see_hid, fix.see_hid_ms);
}

/*
 * The davinci (sm7150_default()): adsp_see=2 and adsp_see_hid=2 with no boot-arg, so the screen rotates. Each off by its own 0; adsp_see=1
 * leaves the default hid off with no line; any other board, or adsp=0, has neither.
 */
static void
sm7150_defaults(void)
{
	test_sm7150 = true;
	boot_args = "";
	fixes_read();
	/* (see_trim=1 is the default since d4fd4aa450: mag_cal (bit 16) and ambient_light (bit 3) are not started: 0x3001f before) */
	CHECK(fix.see == 2 && fix.see_hid == 2 && fix.see_stream == 0x20017 && fix.see_env == 7 && fix.see_als_hz == 5 && fix.see_mag_cal == 1, "the davinci streams and gives it: %u %u", fix.see, fix.see_hid);
	CHECK(logged("the sensors' client is ON (adsp_see=2)") && logged("given to Darwin (adsp_see_hid=2): at most every 100 ms") &&
	    logged("and the orientation straight to backboardd"), "said: %s", log_text);
	CHECK(hakios_adsp_see_default() == 2, "and imu.c is told the same");
	boot_args = "adsp_see_hid=0";
	fixes_read();
	CHECK(fix.see == 2 && fix.see_hid == 0, "adsp_see_hid=0: streamed, not given: %u %u", fix.see, fix.see_hid);
	boot_args = "adsp_see=0";
	fixes_read();
	CHECK(fix.see == 0 && fix.see_hid == 0, "adsp_see=0: neither: %u %u", fix.see, fix.see_hid);
	boot_args = "adsp_see=1";
	fixes_read();
	CHECK(fix.see == 1 && fix.see_hid == 0 && !logged("is not taken"), "adsp_see=1: looked up only, no line: %u %u: %s", fix.see, fix.see_hid,
	    log_text);
	boot_args = "adsp_see_stream=2";
	fixes_read();
	CHECK(fix.see == 2 && fix.see_hid == 0, "no accelerometer: not given: %u", fix.see_hid);
	boot_args = "adsp_see_hid=1";
	fixes_read();
	CHECK(fix.see_hid == 1, "adsp_see_hid=1 is kept: %u", fix.see_hid);
	boot_args = "adsp=0";
	fixes_read();
	CHECK(fix.see == 0 && fix.see_hid == 0 && hakios_adsp_see_default() == 0, "adsp=0: neither: %u %u", fix.see, fix.see_hid);
	/* another board: off unless set, as before */
	test_sm7150 = false;
	boot_args = "";
	fixes_read();
	CHECK(fix.see == 0 && fix.see_hid == 0 && hakios_adsp_see_default() == 0, "any other board: neither: %u %u", fix.see, fix.see_hid);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} see_scenarios[] = {
		{ "off_by_default", off_by_default }, { "lookups_and_streams", lookups_and_streams }, { "lookup_only", lookup_only },
		{ "dsp_given_up", dsp_given_up }, { "given_to_darwin", given_to_darwin }, { "hid_off_by_default", hid_off_by_default },
		{ "hid_needs_the_stream", hid_needs_the_stream }, { "sm7150_defaults", sm7150_defaults },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(see_scenarios) / sizeof(see_scenarios[0]); i++) {
			printf("%s\n", see_scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(see_scenarios) / sizeof(see_scenarios[0]); i++) {
		if (strcmp(argv[1], see_scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			see_scenarios[i].run();
			if (getenv("ADSP_TEST_LOG") != NULL) {
				fprintf(stderr, "%s\n", log_text);
			}
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
