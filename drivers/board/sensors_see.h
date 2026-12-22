/*
 * The audio DSP's sensors (Qualcomm's "SEE", the sensor domain of the SM7150's LPASS DSP), as a client of the phone's side:
 * the messages we send and the ones that come back, apart from any link, so that the host test (workbench/sensors_see_test.c)
 * runs the same code the kernel does. drivers/board/adsp.c carries the datagrams (QRTR) and keeps one of these.
 *
 * What is on the wire (from the DSP image's own nanopb and QMI tables -- sensor.elf, the "sns_client" service -- and Android's
 * sns_client_api; the first run on the phone is what confirms each id, which is why every datagram of the first ones is
 * written to the log in hex):
 *
 *   QMI service 400 (SNS_CLIENT), version 1. The messages: 0x20 SNS_CLIENT_REQ, answered by 0x20 SNS_CLIENT_RESP (type 2); the
 *   DSP's pushes are indications of type 4: 0x21 SNS_CLIENT_REPORT_IND (and 0x22, the jumbo one, which is never asked for).
 *     request TLV 0x01   u16 count, then the protobuf (at most 1000 bytes); the optional TLV 0x10 (jumbo) is left out
 *     indication TLV 0x01  u64 client id;  TLV 0x02  u16 count, then the protobuf of an event message
 *
 *   The protobuf of a request (sns_client_request_msg, all of it required): 1 suid {1 fixed64 low, 2 fixed64 high},
 *   2 msg_id (fixed32), 3 susp_config {1 client_proc_type = 1 (the application processor), 2 delivery_type = 0 (wakeup)},
 *   4 request (sns_std_request): {1 batching {1 batch_period in microseconds}, 2 payload bytes}.
 *   The events (sns_client_event_msg): 1 suid, 2 repeated {1 msg_id fixed32, 2 timestamp fixed64, 3 payload bytes}.
 *
 *   The sensor whose SUID is well known (0xabababababababab twice), the SUID sensor, answers the message 512 (sns_suid_req:
 *   1 data_type string, 2 register_updates bool) with the event 768 (sns_suid_event: 1 data_type, 2 repeated suid), and with
 *   register_updates again whenever a sensor of that type appears later. A sensor is configured with the message 513
 *   (sns_std_sensor_config: 1 sample_rate float) and sends the event 1025 (sns_std_sensor_event: 1 repeated float, which the
 *   DSP may send packed or one by one, 2 status 0..3).
 *
 * Everything that comes in is the DSP's: no size or tag is trusted to lie inside what arrived, an unknown field is skipped,
 * an unknown message is counted and shown (the first few) and let go of. No floating point: the kernel has none, and a float
 * is taken apart by its bits (see_f32_scaled()). The log lines all begin "adsp: see:".
 */
#ifndef HAKIOS_SENSORS_SEE_H
#define HAKIOS_SENSORS_SEE_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>

#define SEE_SERVICE             400u            /* QRTR service number of SNS_CLIENT */
#define SEE_QMI_CLIENT_MSG      0x20u           /* SNS_CLIENT_REQ and its response */
#define SEE_QMI_REPORT_IND      0x21u
#define SEE_QMI_JUMBO_IND       0x22u
#define SEE_PAYLOAD_MAX         1000u           /* the request's and the indication's payload, from the IDL */
#define SEE_MSG_SUID_REQ        512u
#define SEE_MSG_SUID_EVENT      768u
#define SEE_MSG_SENSOR_CONFIG   513u
#define SEE_MSG_ON_CHANGE       514u            /* start of a sensor that reports on change (light, proximity): no body */
#define SEE_MSG_PROX_EVENT      769u            /* the proximity sensor's own event {1 near (1) or far (0), 2 its raw reading} */
#define SEE_MSG_SENSOR_EVENT    1025u
#define SEE_MSG_CAL_EVENT       1022u           /* a calibration, as the davinci's logs have it: {1 three floats (the bias, by its shape), 3 nine floats, varints} */
#define SEE_SUID_LOW            0xababababababababull   /* the SUID sensor's, both words */
#define SEE_SUID_HIGH           0xababababababababull
#define SEE_MG_PER_MS2_Q16      6682812u        /* 101.97162 milli-g for a metre a second squared, times 65536 */
#define SEE_MILLI_Q16           65536000u       /* 1000 times 65536 */

/* ---- floats by their bits --------------------------------------------------------------------- */

/*
 * An IEEE single (its bits) times scale_q16 / 65536, rounded to the nearest and held to what an int32 takes. A NaN is 0, an
 * infinity is the largest number of its sign, a subnormal is 0.
 */
static inline int32_t
see_f32_scaled(uint32_t bits, uint32_t scale_q16)
{
	uint32_t exponent = bits >> 23 & 0xff;
	bool negative = (bits >> 31) != 0;
	uint64_t product, magnitude;
	int shift;

	if (exponent == 0xff) {
		if ((bits & 0x7fffff) != 0) {
			return 0;
		}
		return negative ? (int32_t)0x80000000u : 0x7fffffff;
	}
	if (exponent == 0) {
		return 0;
	}
	product = (uint64_t)((bits & 0x7fffff) | 0x800000) * scale_q16;        /* below 2^56 */
	shift = 166 - (int)exponent;            /* value x scale / 65536 = product x 2^(exponent - 150 - 16) */
	if (shift >= 58) {
		return 0;
	}
	if (shift <= 0) {
		magnitude = shift <= -8 ? ~0ull : product << -shift;    /* (at least 2^23 x 2^8: past what an int32 takes) */
	} else {
		magnitude = (product + (1ull << (shift - 1))) >> shift;
	}
	if (magnitude > (negative ? 0x80000000ull : 0x7fffffffull)) {
		return negative ? (int32_t)0x80000000u : 0x7fffffff;
	}
	return negative ? (int32_t)(0u - (uint32_t)magnitude) : (int32_t)magnitude;
}

/* The IEEE single of a whole number (0 up to 2^24), for the rate asked for: 50 is 0x42480000. */
static inline uint32_t
see_f32_of(uint32_t n)
{
	uint32_t top = 0;

	if (n == 0) {
		return 0;
	}
	if (n > 0x1000000u) {
		n = 0x1000000u;
	}
	while ((n >> (top + 1)) != 0) {
		top++;
	}
	return (top + 127) << 23 | ((top > 23 ? n >> (top - 23) : n << (23 - top)) & 0x7fffff);
}

/* "-12.345" for -12345: a signed number in thousandths, for the log (no floating point). `size' of 16 holds any. */
static inline const char *
see_milli_str(char *out, size_t size, int32_t milli)
{
	uint32_t magnitude = milli < 0 ? 0u - (uint32_t)milli : (uint32_t)milli;

	snprintf(out, size, "%s%u.%03u", milli < 0 ? "-" : "", magnitude / 1000, magnitude % 1000);
	return out;
}

/* ---- protobuf, the part of it these messages use ------------------------------------------------ */

struct see_w {                          /* a writer into a buffer: `len' counts on past `cap', `over' says some did not fit */
	uint8_t *p;
	uint32_t cap, len;
	bool over;
};

static inline void
see_w_byte(struct see_w *w, uint8_t byte)
{
	if (w->len < w->cap) {
		w->p[w->len] = byte;
	} else {
		w->over = true;
	}
	w->len++;
}

static inline void
see_w_varint(struct see_w *w, uint64_t value)
{
	while (value >= 0x80) {
		see_w_byte(w, (uint8_t)(value | 0x80));
		value >>= 7;
	}
	see_w_byte(w, (uint8_t)value);
}

static inline void
see_w_bytes(struct see_w *w, const void *data, uint32_t length)
{
	for (uint32_t i = 0; i < length; i++) {
		see_w_byte(w, ((const uint8_t *)data)[i]);
	}
}

static inline void
see_w_fixed(struct see_w *w, uint32_t field, uint64_t value, unsigned bytes)
{
	see_w_byte(w, (uint8_t)(field << 3 | (bytes == 8 ? 1 : 5)));
	for (unsigned i = 0; i < bytes; i++) {
		see_w_byte(w, (uint8_t)(value >> (8 * i)));
	}
}

static inline void
see_w_len(struct see_w *w, uint32_t field, const void *data, uint32_t length)
{
	see_w_byte(w, (uint8_t)(field << 3 | 2));
	see_w_varint(w, length);
	see_w_bytes(w, data, length);
}

static inline void
see_w_varfield(struct see_w *w, uint32_t field, uint64_t value)
{
	see_w_byte(w, (uint8_t)(field << 3));
	see_w_varint(w, value);
}

struct see_pb {                         /* a reader over bytes that are not ours */
	const uint8_t *p;
	uint32_t len, at;
	bool bad;
};

struct see_field {
	uint32_t number, wire;
	uint64_t value;                 /* a varint, or a fixed32 or fixed64 */
	const uint8_t *data;            /* wire type 2 */
	uint32_t size;
};

static inline void
see_pb_open(struct see_pb *r, const uint8_t *data, uint32_t length)
{
	r->p = data;
	r->len = length;
	r->at = 0;
	r->bad = false;
}

static inline bool
see_pb_varint(struct see_pb *r, uint64_t *value)
{
	uint64_t v = 0;

	for (unsigned shift = 0; shift < 70; shift += 7) {
		uint8_t byte;

		if (r->at >= r->len) {
			r->bad = true;
			return false;
		}
		byte = r->p[r->at++];
		if (shift < 64) {
			v |= (uint64_t)(byte & 0x7f) << shift;
		}
		if ((byte & 0x80) == 0) {
			*value = v;
			return true;
		}
	}
	r->bad = true;
	return false;
}

/* The next field; false at the end, or (r->bad) where what is there is not protobuf or runs past the end. */
static inline bool
see_pb_next(struct see_pb *r, struct see_field *f)
{
	uint64_t key, length;

	if (r->bad || r->at >= r->len || !see_pb_varint(r, &key)) {
		return false;
	}
	f->number = (uint32_t)(key >> 3);
	f->wire = (uint32_t)(key & 7);
	f->value = 0;
	f->data = NULL;
	f->size = 0;
	switch (f->wire) {
	case 0:
		return see_pb_varint(r, &f->value);
	case 1:
	case 5: {
		unsigned bytes = f->wire == 1 ? 8 : 4;

		if (r->len - r->at < bytes) {
			r->bad = true;
			return false;
		}
		for (unsigned i = 0; i < bytes; i++) {
			f->value |= (uint64_t)r->p[r->at + i] << (8 * i);
		}
		r->at += bytes;
		return true;
	}
	case 2:
		if (!see_pb_varint(r, &length)) {
			return false;
		}
		if (length > r->len - r->at) {
			r->bad = true;
			return false;
		}
		f->data = r->p + r->at;
		f->size = (uint32_t)length;
		r->at += (uint32_t)length;
		return true;
	default:
		r->bad = true;          /* (groups, and anything else) */
		return false;
	}
}

/* ---- QMI ---------------------------------------------------------------------------------------- */

struct see_qmi {
	uint8_t type;                   /* 0 request, 2 response, 4 indication */
	uint16_t transaction, message;
	const uint8_t *tlvs;
	uint16_t length;
};

static inline bool
see_qmi_parse(const uint8_t *data, uint32_t length, struct see_qmi *q)
{
	if (length < 7) {
		return false;
	}
	q->type = data[0];
	q->transaction = (uint16_t)(data[1] | data[2] << 8);
	q->message = (uint16_t)(data[3] | data[4] << 8);
	q->length = (uint16_t)(data[5] | data[6] << 8);
	q->tlvs = data + 7;
	return q->length <= length - 7;
}

/* The value of the TLV of that type (the first), inside the message's own bytes; false if it is not there or runs past. */
static inline bool
see_qmi_tlv(const struct see_qmi *q, uint8_t type, const uint8_t **value, uint16_t *size)
{
	uint32_t at = 0;

	while (q->length - at >= 3) {
		uint16_t n = (uint16_t)(q->tlvs[at + 1] | q->tlvs[at + 2] << 8);

		if (n > q->length - at - 3) {
			return false;
		}
		if (q->tlvs[at] == type) {
			*value = q->tlvs + at + 3;
			*size = n;
			return true;
		}
		at += 3u + n;
	}
	return false;
}

/* A request: the QMI header (type 0), TLV 0x01: count and protobuf. Its length, or 0 if it does not fit or is too long. */
static inline uint32_t
see_qmi_request(uint8_t *out, uint32_t cap, uint16_t transaction, const uint8_t *payload, uint32_t length)
{
	uint32_t total = 7u + 3u + 2u + length;

	if (length == 0 || length > SEE_PAYLOAD_MAX || total > cap) {
		return 0;
	}
	out[0] = 0;
	out[1] = (uint8_t)transaction;
	out[2] = (uint8_t)(transaction >> 8);
	out[3] = SEE_QMI_CLIENT_MSG;
	out[4] = 0;
	out[5] = (uint8_t)(3u + 2u + length);
	out[6] = (uint8_t)((3u + 2u + length) >> 8);
	out[7] = 0x01;
	out[8] = (uint8_t)(2u + length);
	out[9] = (uint8_t)((2u + length) >> 8);
	out[10] = (uint8_t)length;
	out[11] = (uint8_t)(length >> 8);
	memcpy(out + 12, payload, length);
	return total;
}

/* sns_client_request_msg, whole: for the sensor `suid', the message `msg_id', and what the sensor is asked (a std_request). */
static inline uint32_t
see_pb_client_request(uint8_t *out, uint32_t cap, uint64_t suid_low, uint64_t suid_high, uint32_t msg_id, const uint8_t *request,
    uint32_t request_length)
{
	static const uint8_t susp[] = { 0x08, 0x01, 0x10, 0x00 };       /* client_proc_type = APSS, delivery_type = WAKEUP */
	uint8_t suid[18];
	struct see_w s = { suid, sizeof(suid), 0, false }, w = { out, cap, 0, false };

	see_w_fixed(&s, 1, suid_low, 8);
	see_w_fixed(&s, 2, suid_high, 8);
	see_w_len(&w, 1, suid, s.len);
	see_w_fixed(&w, 2, msg_id, 4);
	see_w_len(&w, 3, susp, sizeof(susp));
	see_w_len(&w, 4, request, request_length);
	return w.over ? 0 : w.len;
}

/* The whole QMI message that asks the SUID sensor for the sensors of `data_type', and to be told of later ones. 0: not built. */
static inline uint32_t
see_build_suid_request(uint8_t *out, uint32_t cap, uint16_t transaction, const char *data_type)
{
	uint8_t suid_req[40], std[48], client[96];
	uint32_t length = 0;
	struct see_w a = { suid_req, sizeof(suid_req), 0, false }, b = { std, sizeof(std), 0, false };

	while (data_type[length] != 0) {
		length++;
	}
	if (length == 0 || length > 28) {
		return 0;
	}
	see_w_len(&a, 1, data_type, length);
	see_w_varfield(&a, 2, 1);                       /* register_updates */
	see_w_len(&b, 2, suid_req, a.len);              /* sns_std_request.payload */
	if (a.over || b.over) {
		return 0;
	}
	length = see_pb_client_request(client, sizeof(client), SEE_SUID_LOW, SEE_SUID_HIGH, SEE_MSG_SUID_REQ, std, b.len);
	return length == 0 ? 0 : see_qmi_request(out, cap, transaction, client, length);
}

/* ... and the one that configures a sensor: sample_rate (the bits of a float) and the batch period (0: every event at once). */
static inline uint32_t
see_build_config_request(uint8_t *out, uint32_t cap, uint16_t transaction, uint64_t suid_low, uint64_t suid_high,
    uint32_t rate_bits, uint32_t batch_period_us)
{
	uint8_t config[8], batching[8], std[32], client[96];
	uint32_t length;
	struct see_w c = { config, sizeof(config), 0, false }, b = { batching, sizeof(batching), 0, false },
	    s = { std, sizeof(std), 0, false };

	see_w_fixed(&c, 1, rate_bits, 4);               /* sns_std_sensor_config.sample_rate */
	see_w_varfield(&b, 1, batch_period_us);         /* sns_std_request.batching.batch_period */
	see_w_len(&s, 1, batching, b.len);
	see_w_len(&s, 2, config, c.len);
	if (c.over || b.over || s.over) {
		return 0;
	}
	length = see_pb_client_request(client, sizeof(client), suid_low, suid_high, SEE_MSG_SENSOR_CONFIG, std, s.len);
	return length == 0 ? 0 : see_qmi_request(out, cap, transaction, client, length);
}

/* ... and the one that starts an on-change sensor (ambient_light, proximity): message 514, the std request empty. */
static inline uint32_t
see_build_onchange_request(uint8_t *out, uint32_t cap, uint16_t transaction, uint64_t suid_low, uint64_t suid_high)
{
	uint8_t client[96];
	uint32_t length = see_pb_client_request(client, sizeof(client), suid_low, suid_high, SEE_MSG_ON_CHANGE, NULL, 0);

	return length == 0 ? 0 : see_qmi_request(out, cap, transaction, client, length);
}

/* ---- the events that come back ----------------------------------------------------------------- */

#define SEE_EVENTS_MAX  16u             /* of one message; more are counted and let go of */
#define SEE_FLOATS_MAX  8u

struct see_event {
	uint32_t msg_id;
	uint64_t timestamp;
	const uint8_t *payload;
	uint32_t size;
};

struct see_events {
	uint64_t suid_low, suid_high;
	bool has_suid;
	struct see_event event[SEE_EVENTS_MAX];
	uint32_t count, dropped;
	bool bad;                       /* the bytes ended or ran wrong somewhere: what is before that is in */
};

static inline bool
see_pb_suid(const uint8_t *data, uint32_t size, uint64_t *low, uint64_t *high)
{
	struct see_pb r;
	struct see_field f;
	bool l = false, h = false;

	see_pb_open(&r, data, size);
	while (see_pb_next(&r, &f)) {
		if (f.number == 1 && f.wire == 1) {
			*low = f.value;
			l = true;
		} else if (f.number == 2 && f.wire == 1) {
			*high = f.value;
			h = true;
		}
	}
	return l && h && !r.bad;
}

/* sns_client_event_msg: the SUID of the sensor, and its events (the first SEE_EVENTS_MAX), pointing into `data'. */
static inline void
see_parse_events(const uint8_t *data, uint32_t length, struct see_events *out)
{
	struct see_pb r;
	struct see_field f;

	bzero(out, sizeof(*out));
	see_pb_open(&r, data, length);
	while (see_pb_next(&r, &f)) {
		if (f.number == 1 && f.wire == 2) {
			out->has_suid = see_pb_suid(f.data, f.size, &out->suid_low, &out->suid_high);
		} else if (f.number == 2 && f.wire == 2) {
			struct see_event e = { 0, 0, NULL, 0 };
			struct see_pb in;
			struct see_field g;

			see_pb_open(&in, f.data, f.size);
			while (see_pb_next(&in, &g)) {
				if (g.number == 1 && g.wire == 5) {
					e.msg_id = (uint32_t)g.value;
				} else if (g.number == 2 && g.wire == 1) {
					e.timestamp = g.value;
				} else if (g.number == 3 && g.wire == 2) {
					e.payload = g.data;
					e.size = g.size;
				}
			}
			out->bad |= in.bad;
			if (out->count < SEE_EVENTS_MAX) {
				out->event[out->count++] = e;
			} else {
				out->dropped++;
			}
		}
	}
	out->bad |= r.bad;
}

struct see_sample {
	uint32_t bits[SEE_FLOATS_MAX];  /* the floats, as sent */
	uint32_t count;                 /* how many there were (more than SEE_FLOATS_MAX are counted, not kept) */
	int32_t status;                 /* -1: none */
	int32_t enum1;                  /* field 1 as a varint (the proximity event's near = 1, far = 0); -1: none */
};

/* sns_std_sensor_event: the floats, packed or one by one, and the status. False if the bytes are not that. */
static inline bool
see_parse_sample(const uint8_t *data, uint32_t length, struct see_sample *s)
{
	struct see_pb r;
	struct see_field f;

	bzero(s, sizeof(*s));
	s->status = -1;
	s->enum1 = -1;
	see_pb_open(&r, data, length);
	while (see_pb_next(&r, &f)) {
		if (f.number == 1 && f.wire == 5) {
			if (s->count < SEE_FLOATS_MAX) {
				s->bits[s->count] = (uint32_t)f.value;
			}
			s->count++;
		} else if (f.number == 1 && f.wire == 2) {
			for (uint32_t at = 0; f.size - at >= 4; at += 4) {
				if (s->count < SEE_FLOATS_MAX) {
					s->bits[s->count] = (uint32_t)f.data[at] | (uint32_t)f.data[at + 1] << 8 | (uint32_t)f.data[at + 2] << 16 |
					    (uint32_t)f.data[at + 3] << 24;
				}
				s->count++;
			}
		} else if (f.number == 1 && f.wire == 0) {
			s->enum1 = (int32_t)(f.value & 0xff);
		} else if (f.number == 2 && f.wire == 0) {
			s->status = (int32_t)(f.value & 0xff);
		}
	}
	return !r.bad;
}

/* sns_suid_event: the data type (a string) and the SUIDs of the sensors of it. */
#define SEE_SUIDS_MAX   4u
struct see_suid_event {
	char data_type[32];
	uint64_t low[SEE_SUIDS_MAX], high[SEE_SUIDS_MAX];
	uint32_t count;                 /* kept (the first SEE_SUIDS_MAX) */
};

static inline bool
see_parse_suid_event(const uint8_t *data, uint32_t length, struct see_suid_event *e)
{
	struct see_pb r;
	struct see_field f;

	bzero(e, sizeof(*e));
	see_pb_open(&r, data, length);
	while (see_pb_next(&r, &f)) {
		if (f.number == 1 && f.wire == 2) {
			uint32_t n = f.size < sizeof(e->data_type) - 1 ? f.size : (uint32_t)sizeof(e->data_type) - 1;

			for (uint32_t i = 0; i < n; i++) {      /* (only what can be shown) */
				e->data_type[i] = f.data[i] >= 0x20 && f.data[i] <= 0x7e ? (char)f.data[i] : '?';
			}
			e->data_type[n] = 0;
		} else if (f.number == 2 && f.wire == 2 && e->count < SEE_SUIDS_MAX) {
			if (see_pb_suid(f.data, f.size, &e->low[e->count], &e->high[e->count])) {
				e->count++;
			}
		}
	}
	return !r.bad;
}

/* ---- the client: what it asks, and what it does with what comes back ---------------------------- */

/* The data types it knows by name (the phone's sensors_list.txt has them all), and a bit each in the masks. */
#define SEE_TYPES       18u
#define SEE_ACCEL       (1u << 0)
#define SEE_GYRO        (1u << 1)
#define SEE_MAG         (1u << 2)
#define SEE_ALS         (1u << 3)       /* on change */
#define SEE_PROX        (1u << 4)       /* on change */
#define SEE_CALIBRATIONS_SHOWN 40u              /* calibration events said in a run, at most */
#define SEE_MAG_CAL     (1u << 16)      /* the DSP's calibrated magnetometer (sns_mag_cal), slot 16 */
#define SEE_ON_CHANGE   SEE_PROX        /* started by 514; the light sensor too unless als_hz says a rate (it is a stream type the TCS3701 driver wants asked at a rate) */
#define SEE_MAG_RATE_MAX 20u            /* Hz: a magnetometer is asked for no more than this */
static const char *const see_type_name[SEE_TYPES] = {
	"accel", "gyro", "mag", "ambient_light", "proximity", "device_orient", "gravity", "rotv", "game_rv", "geomag_rv", "ori",
	"pickup", "tilt", "sig_motion", "pedometer", "sensor_temperature", "mag_cal", "ambient_light_cal_strm",
};

struct see_slot {
	uint64_t suid_low, suid_high;
	uint16_t transaction;           /* of our last request for it */
	bool asked, have, configured, answered;
	uint32_t events, since_stat, logged;
	uint64_t last_timestamp;
	struct see_sample last;
};

enum see_state { SEE_OFF, SEE_WAITING, SEE_RUNNING, SEE_STOPPED };

struct see_client {
	enum see_state state;
	uint32_t level;                 /* 1: look the sensors up; 2: and stream the ones in stream_mask */
	uint32_t rate_hz, lookup_mask, stream_mask, log_first, stats_max;
	uint32_t als_hz;                /* after see_init(): the rate the light sensor is asked at (513); 0: on change (514) */
	uint32_t node, port;            /* the DSP's service */
	uint16_t transaction;
	uint64_t began_us, stat_us;
	uint32_t stats_done, datagrams, bad, unknown_shown, calibrations_shown, sent, send_failed, other_data_types;
	bool stat_started;
	bool streaming;                 /* some configuration has gone out: a DEL_CLIENT is due at the end */
	uint32_t configs_sent;          /* configurations (513 / 514) that went out, all told (the dark-screen restart counts them) */
	struct see_slot slot[SEE_TYPES];
	/* the way out: a QMI message to the service; 0 if it went */
	int (*send)(void *context, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);
	void *context;
	/*
	 * Where each sample goes besides the log, if anyone wants it (see_set_sink): called for every sensor event that parses, on the
	 * thread that took the datagram, with whatever lock the caller holds -- it must not wait on anything. SLOT is the data type's
	 * index (SEE_ACCEL, SEE_GYRO ... as bit numbers); TIMESTAMP is the DSP's own tick count.
	 */
	void (*sink)(void *context, unsigned slot, const struct see_sample *sample, uint64_t timestamp);
	void *sink_context;
};

static inline void
see_init(struct see_client *c, uint32_t level, uint32_t rate_hz, uint32_t lookup_mask, uint32_t stream_mask, uint32_t log_first,
    uint32_t stats_max, int (*send)(void *, uint32_t, uint32_t, const uint8_t *, uint32_t), void *context)
{
	bzero(c, sizeof(*c));
	c->level = level > 2 ? 2 : level;
	c->rate_hz = rate_hz < 1 ? 1 : rate_hz > 400 ? 400 : rate_hz;
	c->stream_mask = c->level >= 2 ? stream_mask & ((1u << SEE_TYPES) - 1) : 0;
	c->lookup_mask = (lookup_mask | c->stream_mask) & ((1u << SEE_TYPES) - 1);
	c->log_first = log_first;
	c->stats_max = stats_max;
	c->send = send;
	c->context = context;
	c->state = c->level == 0 ? SEE_OFF : SEE_WAITING;
}

/* After see_init() (which clears all): the sink every parsed sensor event is also given to. NULL: none. */
static inline void
see_set_sink(struct see_client *c, void (*sink)(void *, unsigned, const struct see_sample *, uint64_t), void *context)
{
	c->sink = sink;
	c->sink_context = context;
}

static inline void
see_send(struct see_client *c, const uint8_t *message, uint32_t length, int *error)
{
	*error = c->send(c->context, c->node, c->port, message, length);
	if (*error == 0) {
		c->sent++;
	} else {
		c->send_failed++;
	}
}

/* Ask the SUID sensor for every data type wanted (the service is known: node and port set). */
static inline void
see_lookup_all(struct see_client *c)
{
	uint8_t message[128];

	for (unsigned i = 0; i < SEE_TYPES; i++) {
		struct see_slot *s = &c->slot[i];
		uint32_t length;
		int error;

		if ((c->lookup_mask & (1u << i)) == 0) {
			continue;
		}
		s->transaction = ++c->transaction;
		length = see_build_suid_request(message, sizeof(message), s->transaction, see_type_name[i]);
		if (length == 0) {
			continue;
		}
		see_send(c, message, length, &error);
		if (error != 0) {
			printf("adsp: see: the request for \"%s\" is NOT SENT (%d): the rest is left\n", see_type_name[i], error);
			break;
		}
		s->asked = true;
	}
}

/* The service has appeared (QRTR's NEW_SERVER): ask the SUID sensor for every data type wanted. Once until it has gone. */
static inline void
see_server_up(struct see_client *c, uint32_t node, uint32_t port, uint64_t now_us)
{
	if (c->state != SEE_WAITING) {
		return;
	}
	c->state = SEE_RUNNING;
	c->node = node;
	c->port = port;
	c->began_us = now_us;
	c->stat_started = false;
	printf("adsp: see: THE SENSORS' SERVICE (400) IS THERE at node %u port %u: level %u, looking up %#x, streaming %#x at %u Hz\n",
	    node, port, c->level, c->lookup_mask, c->stream_mask, c->rate_hz);
	see_lookup_all(c);
}

/* The service has gone (DEL_SERVER, BYE, the link down): back to waiting, the SUIDs forgotten, the counts kept. */
static inline void
see_server_down(struct see_client *c)
{
	if (c->state != SEE_RUNNING) {
		return;
	}
	c->state = SEE_WAITING;
	c->streaming = false;
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		struct see_slot *s = &c->slot[i];

		s->asked = s->have = s->configured = s->answered = false;
	}
	printf("adsp: see: the sensors' service has gone; it is asked again if it comes back\n");
}

static inline int
see_slot_of(const struct see_client *c, uint64_t low, uint64_t high)
{
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		if (c->slot[i].have && c->slot[i].suid_low == low && c->slot[i].suid_high == high) {
			return (int)i;
		}
	}
	return -1;
}

static inline void
see_log_sample(struct see_client *c, unsigned i, const struct see_event *e, const struct see_sample *s)
{
	char text[16];
	char line[80] = "", inmg[48] = "";
	size_t at = 0, at_mg = 0;

	for (uint32_t k = 0; k < s->count && k < 3; k++) {
		at += (size_t)snprintf(line + at, sizeof(line) - at, "%s%s", k ? " " : "",
		    see_milli_str(text, sizeof(text), see_f32_scaled(s->bits[k], SEE_MILLI_Q16)));
		if (i == 0) {           /* (the accelerometer: also in milli-g, whole ones, which is what Darwin wants) */
			at_mg += (size_t)snprintf(inmg + at_mg, sizeof(inmg) - at_mg, "%s%d", k ? " " : "",
			    (int)see_f32_scaled(s->bits[k], SEE_MG_PER_MS2_Q16));
		}
	}
	printf("adsp: see: %s #%u ts %llu: %u values %s%s (status %d)%s%s\n", see_type_name[i], c->slot[i].events,
	    (unsigned long long)e->timestamp, s->count, line, i == 0 ? " m/s2" : i == 1 ? " rad/s" : "", s->status,
	    i == 0 ? ", milli-g " : "", inmg);
}

static inline void
see_stats(struct see_client *c, uint64_t now_us)
{
	uint64_t span;

	if (!c->stat_started) {         /* (the first window begins with the first event, not with the service) */
		c->stat_started = true;
		c->stat_us = now_us;
		return;
	}
	span = now_us - c->stat_us;
	if (span < 1000000 || c->stats_done >= c->stats_max) {
		return;
	}
	c->stats_done++;
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		struct see_slot *s = &c->slot[i];
		uint32_t tenths = (uint32_t)((uint64_t)s->since_stat * 10000000ull / span);
		char value[3][16];

		if (s->since_stat == 0) {
			continue;
		}
		for (uint32_t k = 0; k < 3; k++) {
			int32_t v = k < s->last.count ? see_f32_scaled(s->last.bits[k], i == 0 ? SEE_MG_PER_MS2_Q16 : SEE_MILLI_Q16) : 0;

			if (i == 0) {           /* (the accelerometer's: whole milli-g; the others' in thousandths of their unit) */
				snprintf(value[k], sizeof(value[k]), "%d", (int)v);
			} else {
				see_milli_str(value[k], sizeof(value[k]), v);
			}
		}
		printf("adsp: see: stats %u: %s %u events in %llu ms = %u.%u a second, %u in all; last %s %s %s%s (status %d)\n",
		    c->stats_done, see_type_name[i], s->since_stat, (unsigned long long)(span / 1000), tenths / 10, tenths % 10,
		    s->events, value[0], value[1], value[2], i == 0 ? " mg" : "", s->last.status);
		s->since_stat = 0;
	}
	c->stat_us = now_us;
}

/*
 * The configuration of slot I: a stream at its rate (513, with BATCH_US as the batch period; 0 = no batching) or the start of an
 * on-change sensor (514, which has no batch; with BATCH_US != 0 it is not sent). 0 if it went, else an error (-1: nothing to send).
 */
static inline int
see_send_config(struct see_client *c, unsigned i, uint32_t batch_us, bool *on_change_out, uint32_t *hz_out)
{
	struct see_slot *s = &c->slot[i];
	uint8_t message[128];
	uint32_t length, hz = (i == 2 || i == 16) && c->rate_hz > SEE_MAG_RATE_MAX ? SEE_MAG_RATE_MAX : (i == 3 || i == 17) &&
	    c->als_hz != 0 ? c->als_hz : c->rate_hz;
	bool on_change = (SEE_ON_CHANGE & (1u << i)) != 0 || (i == 3 && c->als_hz == 0);
	int error = -1;

	*on_change_out = on_change;
	*hz_out = hz;
	if (on_change && batch_us != 0) {
		return -1;
	}
	s->transaction = ++c->transaction;
	length = on_change ? see_build_onchange_request(message, sizeof(message), s->transaction, s->suid_low, s->suid_high) :
	    see_build_config_request(message, sizeof(message), s->transaction, s->suid_low, s->suid_high, see_f32_of(hz), batch_us);
	if (length == 0) {
		return -1;
	}
	see_send(c, message, length, &error);
	if (error == 0) {
		c->configs_sent++;
	}
	return error;
}

/*
 * The dark screen, batch mode: the stream configurations of every slot that is configured, sent again with BATCH_US as the batch
 * period (0 puts the normal ones back). The on-change sensors are left alone. Returns how many went out.
 */
static inline uint32_t
see_resend_configs(struct see_client *c, uint32_t batch_us)
{
	uint32_t sent = 0;

	for (unsigned i = 0; i < SEE_TYPES; i++) {
		bool on_change;
		uint32_t hz;

		if (!c->slot[i].configured || !c->slot[i].have) {
			continue;
		}
		if ((SEE_ON_CHANGE & (1u << i)) != 0 || (i == 3 && c->als_hz == 0)) {
			continue;
		}
		if (see_send_config(c, i, batch_us, &on_change, &hz) == 0) {
			sent++;
		}
	}
	return sent;
}

/* The dark screen, stop mode, after the DEL_CLIENT: the DSP has dropped every stream, so nothing is configured any more. */
static inline void
see_streams_dropped(struct see_client *c)
{
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		c->slot[i].configured = false;
	}
	c->streaming = false;
}

/* The lit screen, stop mode: forget the SUIDs and ask for them again; each SUID event then brings its configuration. */
static inline void
see_restart_streams(struct see_client *c)
{
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		struct see_slot *s = &c->slot[i];

		s->asked = s->have = s->configured = s->answered = false;
	}
	c->streaming = false;
	see_lookup_all(c);
}

static inline void
see_handle_suid_event(struct see_client *c, const struct see_event *e)
{
	struct see_suid_event suid;

	if (!see_parse_suid_event(e->payload, e->size, &suid)) {
		printf("adsp: see: a SUID event that does not parse (%u bytes)\n", e->size);
		c->bad++;
		return;
	}
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		struct see_slot *s = &c->slot[i];
		int error;

		if (strcmp(suid.data_type, see_type_name[i]) != 0) {
			continue;
		}
		if (suid.count == 0) {
			printf("adsp: see: THERE IS NO SENSOR of the type \"%s\" (the SUID sensor knows none)\n", suid.data_type);
			return;
		}
		s->suid_low = suid.low[0];
		s->suid_high = suid.high[0];
		s->have = true;
		printf("adsp: see: SENSOR \"%s\": SUID %016llx%016llx (%u of them)\n", suid.data_type, (unsigned long long)s->suid_high,
		    (unsigned long long)s->suid_low, suid.count);
		if (c->level >= 2 && (c->stream_mask & (1u << i)) != 0 && !s->configured) {
			bool on_change;
			uint32_t hz;

			error = see_send_config(c, i, 0, &on_change, &hz);
			if (on_change) {
				printf("adsp: see: \"%s\" is asked to report on change (514): %s\n", suid.data_type, error == 0 ? "SENT" :
				    "NOT SENT");
			} else {
				printf("adsp: see: \"%s\" is asked to stream at %u Hz: %s\n", suid.data_type, hz, error == 0 ? "SENT" :
				    "NOT SENT");
			}
			if (error == 0) {
				s->configured = true;
				c->streaming = true;
			}
		}
		return;
	}
	if (c->other_data_types++ < 8) {
		printf("adsp: see: a SUID event for a type this does not ask for: \"%s\" (%u SUIDs)\n", suid.data_type, suid.count);
	}
}

/* A calibration event, only said: whose it is, its three floats in thousandths, and its varints as field=value. */
static inline void
see_log_calibration(struct see_client *c, int i, const struct see_event *e)
{
	struct see_sample sample;
	struct see_pb r;
	struct see_field f;
	char text[16], bias[64] = "", rest[64] = "";
	size_t at = 0, at_rest = 0;

	if (c->calibrations_shown >= SEE_CALIBRATIONS_SHOWN || !see_parse_sample(e->payload, e->size, &sample)) {
		return;
	}
	c->calibrations_shown++;
	for (uint32_t k = 0; k < sample.count && k < 3; k++) {
		at += (size_t)snprintf(bias + at, sizeof(bias) - at, " %s", see_milli_str(text, sizeof(text), see_f32_scaled(sample.bits[k], SEE_MILLI_Q16)));
	}
	see_pb_open(&r, e->payload, e->size);
	while (see_pb_next(&r, &f)) {
		if (f.wire == 0 && at_rest < sizeof(rest)) {
			at_rest += (size_t)snprintf(rest + at_rest, sizeof(rest) - at_rest, " %u=%llu", f.number, (unsigned long long)f.value);
		}
	}
	printf("adsp: see: calibration from \"%s\": bias%s, fields%s (%u bytes)\n", i < 0 ? "a sensor not asked for" : see_type_name[i], bias, rest,
	    e->size);
}

static inline void
see_handle_events(struct see_client *c, const uint8_t *payload, uint32_t length, uint64_t now_us)
{
	struct see_events events;

	see_parse_events(payload, length, &events);
	if (events.bad) {
		c->bad++;
		if (c->bad <= 8) {
			printf("adsp: see: an event message that does not parse to its end (%u bytes, %u events before that)\n", length,
			    events.count);
		}
	}
	for (uint32_t n = 0; n < events.count; n++) {
		const struct see_event *e = &events.event[n];

		if (e->msg_id == SEE_MSG_SUID_EVENT) {
			see_handle_suid_event(c, e);
		} else if ((e->msg_id == SEE_MSG_SENSOR_EVENT || (e->msg_id == SEE_MSG_PROX_EVENT && events.has_suid &&
		    see_slot_of(c, events.suid_low, events.suid_high) == 4)) && events.has_suid) {
			int i = see_slot_of(c, events.suid_low, events.suid_high);
			struct see_sample sample;

			if (i < 0 || !see_parse_sample(e->payload, e->size, &sample)) {
				if (c->unknown_shown++ < 8) {
					printf("adsp: see: a sensor event of a SUID that was not asked for, or one that does not parse (%u bytes)\n",
					    e->size);
				}
				continue;
			}
			c->slot[i].events++;
			c->slot[i].since_stat++;
			c->slot[i].last_timestamp = e->timestamp;
			c->slot[i].last = sample;
			if (c->slot[i].logged < c->log_first) {
				c->slot[i].logged++;
				see_log_sample(c, (unsigned)i, e, &sample);
			}
			see_stats(c, now_us);
			if (c->sink != NULL) {
				c->sink(c->sink_context, (unsigned)i, &sample, e->timestamp);
			}
		} else if (e->msg_id == SEE_MSG_CAL_EVENT && events.has_suid) {
			see_log_calibration(c, see_slot_of(c, events.suid_low, events.suid_high), e);
		} else if (c->unknown_shown++ < 8) {
			char hex[40] = "";

			for (uint32_t k = 0; k < e->size && k < 16; k++) {
				snprintf(hex + 2 * k, sizeof(hex) - 2 * k, "%02x", e->payload[k]);
			}
			printf("adsp: see: an event of an id this does not use: %u (%#x), %u bytes: %s\n", e->msg_id, e->msg_id, e->size, hex);
		}
	}
	if (events.dropped != 0 && c->unknown_shown++ < 8) {
		printf("adsp: see: %u events of one message past the %u this takes: let go of\n", events.dropped, SEE_EVENTS_MAX);
	}
}

/* A datagram from the service (its QMI message). */
static inline void
see_input(struct see_client *c, uint64_t now_us, const uint8_t *data, uint32_t length)
{
	struct see_qmi q;
	const uint8_t *value;
	uint16_t size;

	if (c->state != SEE_RUNNING) {
		return;
	}
	c->datagrams++;
	if (!see_qmi_parse(data, length, &q)) {
		c->bad++;
		printf("adsp: see: a datagram of %u bytes that is no QMI message\n", length);
		return;
	}
	if (q.type == 2 && q.message == SEE_QMI_CLIENT_MSG) {
		/* the answer to one of our requests: TLV 0x02, the standard result (u16 result, u16 error) */
		if (see_qmi_tlv(&q, 0x02, &value, &size) && size >= 4) {
			uint32_t result = (uint32_t)(value[0] | value[1] << 8), error = (uint32_t)(value[2] | value[3] << 8);

			for (unsigned i = 0; i < SEE_TYPES; i++) {
				if (c->slot[i].asked && c->slot[i].transaction == q.transaction) {
					c->slot[i].answered = true;
					if (result != 0 || c->slot[i].events == 0) {
						printf("adsp: see: request %u (\"%s\") ANSWERED: result %u, error %u\n", q.transaction,
						    see_type_name[i], result, error);
					}
					return;
				}
			}
			printf("adsp: see: request %u ANSWERED: result %u, error %u\n", q.transaction, result, error);
		} else {
			printf("adsp: see: an answer without a result (transaction %u)\n", q.transaction);
		}
	} else if (q.type == 4 && q.message == SEE_QMI_REPORT_IND) {
		if (!see_qmi_tlv(&q, 0x02, &value, &size) || size < 2) {
			c->bad++;
			printf("adsp: see: a report without its payload\n");
			return;
		}
		length = (uint32_t)(value[0] | value[1] << 8);
		if (length > (uint32_t)size - 2) {
			length = (uint32_t)size - 2;
		}
		see_handle_events(c, value + 2, length, now_us);
	} else if (c->unknown_shown++ < 8) {
		printf("adsp: see: a QMI message this does not use: type %u, id %#x, %u bytes\n", q.type, q.message, q.length);
	}
}

/*
 * The end: no more is sent or taken, a summary is written. True if some sensor has been configured, so that the glue tells
 * the DSP the client is gone (QRTR's DEL_CLIENT), which stops the streams.
 */
static inline bool
see_stop(struct see_client *c)
{
	bool was = c->state != SEE_OFF && c->state != SEE_STOPPED, streaming = c->streaming;

	if (!was) {
		return false;
	}
	c->state = SEE_STOPPED;
	c->streaming = false;
	printf("adsp: see: STOPPED: %u datagrams in, %u requests out (%u not sent), %u that did not parse\n", c->datagrams, c->sent,
	    c->send_failed, c->bad);
	for (unsigned i = 0; i < SEE_TYPES; i++) {
		if (c->slot[i].asked || c->slot[i].have) {
			printf("adsp: see: %s: %s%s%s, %u events\n", see_type_name[i], c->slot[i].have ? "SUID known" : "NO SUID",
			    c->slot[i].configured ? ", streamed" : "", c->slot[i].answered ? ", answered" : ", NOT ANSWERED",
			    c->slot[i].events);
		}
	}
	return streaming;
}

#endif /* HAKIOS_SENSORS_SEE_H */
