/*
 * QMI LOC, the modem's location service (QMI service 16), for one GPS session: the requests the session
 * sends, the datagrams it reads back, and the session's steps. Pure arithmetic and parsing, so the host
 * tests compile it (workbench/gps_loc_test.c). sm7150_mpss.c sends what loc_build_request() makes, feeds
 * each datagram from the modem to loc_read() and loc_step(), and logs what the session reports. It
 * never logs a position.
 *
 * Where the numbers come from: the message numbers, TLV types and the register mask are those of
 * munch-x55 (Akhdaa 821ec533, x55.c, the LOC section) and of the sunfish port of its loc.c (lopro104,
 * 2541e615). The Qualcomm header (location_service_v02.h) is not in this tree: every value below is
 * UNCONFIRMED against it, and the comment beside each one says where it was taken from.
 *
 * What is never sent: XTRA (0xa7, 0x35, 0x37), predicted orbits, the engine lock (0x3a), server setup,
 * and anything that writes the modem's storage. Position and UTC injection (0x39, 0x38) are not made
 * here: the session runs on the modem's own time and its own search.
 *
 * The modem's data is not trusted: every length is checked against what arrived, a count is taken only
 * from what fits, and a reply that does not answer the request in flight is ignored.
 */
#ifndef HAKIOS_LOC_QMI_H
#define HAKIOS_LOC_QMI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define LOC_SERVICE             16
#define LOC_MSG_REG_EVENTS      0x21    /* munch LOC_REG_EVENTS */
#define LOC_MSG_START           0x22    /* munch LOC_START */
#define LOC_MSG_STOP            0x23    /* munch LOC_STOP */
#define LOC_MSG_POSITION        0x24    /* indication: munch LOC_POSITION_REPORT */
#define LOC_MSG_SV_INFO         0x25    /* indication: munch LOC_SV_INFO */
#define LOC_MSG_ENGINE_STATE    0x2b    /* indication: munch LOC_ENGINE_STATE */
#define LOC_MSG_SET_MODE        0x4a    /* munch LOC_SET_OPERATION_MODE */
#define LOC_MODE_STANDALONE     4       /* munch: "standalone" (UNCONFIRMED against the enum) */
/* munch's event mask: bits 0, 1, 7, 8 (position, SV info, engine state, fix state, by munch's names; UNCONFIRMED).
 * The XTRA request bit (0x20) is left out. */
#define LOC_EVENT_MASK          0x183u
#define LOC_SESSION_ID          1
#define LOC_SV_ENTRY            28      /* bytes per satellite in an SV report (munch loc_satellites) */
#define LOC_SV_MAX              64      /* a count above this is taken as wrong (munch GNSS_SATS) */
#define LOC_TECH_SATELLITE      1u      /* technology used, bit 0: satellite (libqmi qmi-enums-loc.h:195, TLV 0x23) */

enum loc_phase { LOC_ABSENT, LOC_FOUND, LOC_SETUP, LOC_RUNNING, LOC_STOPPING };

struct loc_session {
	uint32_t node, port;            /* the modem's LOC service, with its version (instance & 0xff) */
	uint32_t version;
	uint8_t phase;
	uint16_t txn;                   /* transaction of the request in flight */
	uint16_t pending;               /* its message, 0 when none is in flight */
	uint32_t refused;               /* the last refused reply's code: result << 16 | error */
	uint32_t reports, fixes, sv_reports;
	uint32_t sv_seen, sv_used;      /* the last SV report, the last position report's used list */
	bool engine_known;
	uint32_t engine_state;
	bool pos_known;
	uint32_t pos_status;            /* the last position report's session status */
};

/* What one datagram from the modem says. Pointers are not kept: everything is copied out. */
struct loc_reply {
	uint8_t kind;                   /* 2: a reply to a request, 4: an indication */
	uint16_t txn, message;
	bool result;                    /* a reply's result TLV (0x02) was read */
	bool has_status;                /* an indication's status (TLV 0x01), or a reply's code */
	uint32_t code;                  /* a reply: result << 16 | error; an indication: its status */
	bool has_fix;                   /* latitude, longitude, accuracy present and technology used is satellite (a position report) */
	uint8_t session;                /* a position report's session id (TLV 0x02); 1 when absent (munch: the same default) */
	uint32_t accuracy_bits;         /* float32, metres (munch: TLV 0x12) */
	uint64_t utc_ms;                /* the modem's UTC of the fix, 0 when absent (munch: TLV 0x25) */
	uint32_t used;                  /* satellites in a position report's used list (munch: TLV 0x2c) */
	uint32_t sv;                    /* satellites in an SV report (munch: TLV 0x10) */
};

/* indication flags from loc_indication() */
#define LOC_NEW_FIX     1u           /* the first fix of the session */
#define LOC_ENGINE_NEW  2u           /* the engine state changed */
#define LOC_STATUS_NEW  4u           /* the position report's session status: the first report, or a change */

static inline uint16_t
loc_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t
loc_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A TLV of `width' bytes of `value', little-endian: type, length (16 bits), value. Returns its size. */
static inline unsigned
loc_put_tlv(uint8_t *p, uint8_t type, uint64_t value, unsigned width)
{
	p[0] = type;
	p[1] = (uint8_t)width;
	p[2] = 0;
	for (unsigned i = 0; i < width; i++) {
		p[3 + i] = (uint8_t)(value >> (8 * i));
	}
	return 3 + width;
}

/*
 * A request for `message' in transaction `txn': the QMI header (flags 0, transaction, message, length), then
 * the TLVs this session sends for it. Returns the size, or 0 for a message this file does not make or when
 * the buffer is too small.
 */
static inline unsigned
loc_build_request(uint8_t *q, unsigned cap, uint16_t txn, uint16_t message)
{
	uint8_t t[48];
	unsigned n;

	switch (message) {
	case LOC_MSG_REG_EVENTS:
		n = loc_put_tlv(t, 0x01, LOC_EVENT_MASK, 8);
		break;
	case LOC_MSG_SET_MODE:
		n = loc_put_tlv(t, 0x01, LOC_MODE_STANDALONE, 4);
		break;
	case LOC_MSG_START:
		n = loc_put_tlv(t, 0x01, LOC_SESSION_ID, 1);
		n += loc_put_tlv(t + n, 0x10, 1, 4);        /* periodic (munch: recurrence) */
		n += loc_put_tlv(t + n, 0x11, 3, 4);        /* high accuracy */
		n += loc_put_tlv(t + n, 0x12, 1, 4);        /* interim reports */
		n += loc_put_tlv(t + n, 0x13, 1000, 4);     /* interval, ms */
		break;
	case LOC_MSG_STOP:
		n = loc_put_tlv(t, 0x01, LOC_SESSION_ID, 1);
		break;
	default:
		return 0;
	}
	if (cap < 7 + n) {
		return 0;
	}
	q[0] = 0;
	q[1] = (uint8_t)txn;
	q[2] = (uint8_t)(txn >> 8);
	q[3] = (uint8_t)message;
	q[4] = (uint8_t)(message >> 8);
	q[5] = (uint8_t)n;
	q[6] = (uint8_t)(n >> 8);
	memcpy(q + 7, t, n);
	return 7 + n;
}

/*
 * One datagram from the modem's LOC service, copied into r. False when it is not a reply or an indication, is
 * cut short, or a TLV runs past its end. Each TLV's length is checked before its value is read.
 */
static inline bool
loc_read(const uint8_t *q, uint32_t len, struct loc_reply *r)
{
	bool lat = false, lon = false, acc = false, sat = false;
	uint32_t at = 7;

	memset(r, 0, sizeof(*r));
	r->session = LOC_SESSION_ID;
	/* len is the QMI length: the caller passes the QRTR size, not the chunk, which the modem pads to 4 bytes */
	if (len < 7 || (q[0] != 2 && q[0] != 4) || loc_le16(q + 5) != len - 7) {
		return false;
	}
	r->kind = q[0];
	r->txn = loc_le16(q + 1);
	r->message = loc_le16(q + 3);
	while (at < len) {
		if (len - at < 3) {
			return false;
		}
		uint8_t type = q[at];
		uint16_t n = loc_le16(q + at + 1);
		const uint8_t *v = q + at + 3;

		if (n > len - at - 3) {
			return false;
		}
		if (r->kind == 2 && type == 0x02 && n == 4) {
			r->result = true;
			r->code = (uint32_t)loc_le16(v) << 16 | loc_le16(v + 2);
		} else if (r->kind == 4 && type == 0x01 && n == 4) {
			r->has_status = true;
			r->code = loc_le32(v);
		} else if (r->kind == 4 && r->message == LOC_MSG_POSITION) {
			if (type == 0x10 && n == 8) {
				lat = true;
			} else if (type == 0x11 && n == 8) {
				lon = true;
			} else if (type == 0x12 && n == 4) {
				acc = true;
				r->accuracy_bits = loc_le32(v);
			} else if (type == 0x23 && n == 4) {
				sat = (loc_le32(v) & LOC_TECH_SATELLITE) != 0;
			} else if (type == 0x25 && n == 8) {
				r->utc_ms = (uint64_t)loc_le32(v) | (uint64_t)loc_le32(v + 4) << 32;
			} else if (type == 0x2c && n >= 1 && v[0] <= (n - 1) / 2) {
				r->used = v[0];
			} else if (type == 0x02 && n == 1) {
				r->session = v[0];
			}
		} else if (r->kind == 4 && r->message == LOC_MSG_SV_INFO && type == 0x10 && n >= 1 &&
		    v[0] <= (n - 1) / LOC_SV_ENTRY && v[0] <= LOC_SV_MAX) {
			r->sv = v[0];
		}
		at += 3 + n;
	}
	r->has_fix = lat && lon && acc && sat;
	return true;
}

/* The session's first step (r NULL: start, the event mask asked for) or the next step after a reply r. Returns the
 * message to send now (its transaction is s->txn), or 0 when nothing is to be sent. */
static inline uint16_t
loc_step(struct loc_session *s, const struct loc_reply *r)
{
	uint16_t msg = 0;

	if (r == NULL) {
		if (s->phase != LOC_FOUND) {
			return 0;
		}
		s->phase = LOC_SETUP;
		msg = LOC_MSG_REG_EVENTS;
	} else {
		if (r->kind != 2 || s->pending == 0 || r->txn != s->txn || r->message != s->pending) {
			return 0;               /* not the reply to the request in flight */
		}
		s->pending = 0;
		if (!r->result || r->code != 0) {
			s->refused = r->code;   /* the modem refused it: nothing further is asked */
			s->phase = LOC_FOUND;
			return 0;
		}
		switch (r->message) {
		case LOC_MSG_REG_EVENTS:
			msg = LOC_MSG_SET_MODE;
			break;
		case LOC_MSG_SET_MODE:
			msg = LOC_MSG_START;
			break;
		case LOC_MSG_START:
			s->phase = LOC_RUNNING;
			return 0;
		case LOC_MSG_STOP:
			s->phase = LOC_FOUND;
			return 0;
		default:
			return 0;
		}
	}
	s->txn++;
	s->pending = msg;
	return msg;
}

/* The session's stop: the STOP to send now, or 0 when no session is running or being set up. */
static inline uint16_t
loc_stop(struct loc_session *s)
{
	if (s->phase != LOC_RUNNING && s->phase != LOC_SETUP) {
		return 0;
	}
	s->phase = LOC_STOPPING;
	s->txn++;
	s->pending = LOC_MSG_STOP;
	return LOC_MSG_STOP;
}

/* An indication (a position report, an SV report or the engine state): counted into s; LOC_* flags say what is new. */
static inline unsigned
loc_indication(struct loc_session *s, const struct loc_reply *r)
{
	unsigned flags = 0;

	if (r->kind != 4 || s->phase != LOC_RUNNING) {
		return 0;
	}
	if (r->message == LOC_MSG_POSITION && r->has_status && r->session == LOC_SESSION_ID) {
		s->reports++;
		s->sv_used = r->used;
		if (!s->pos_known || s->pos_status != r->code) {
			flags |= LOC_STATUS_NEW;
		}
		s->pos_known = true;
		s->pos_status = r->code;
		if (r->code == 0 && r->has_fix && s->fixes++ == 0) {
			flags |= LOC_NEW_FIX;
		}
	} else if (r->message == LOC_MSG_SV_INFO) {
		s->sv_reports++;            /* an empty report counts too: 0 satellites in view is a result */
		s->sv_seen = r->sv;
	} else if (r->message == LOC_MSG_ENGINE_STATE && r->has_status) {
		if (!s->engine_known || s->engine_state != r->code) {
			flags |= LOC_ENGINE_NEW;
		}
		s->engine_known = true;
		s->engine_state = r->code;
	}
	return flags;
}

/* A float32 of metres (the modem's accuracy) as whole centimetres, saturated, in integer arithmetic only (the kernel
 * has no floating point here). False for a negative, infinite or NaN value. Rounds down. */
static inline bool
loc_metres_to_cm(uint32_t bits, uint32_t *cm_out)
{
	uint32_t exp = (bits >> 23) & 0xffu;
	uint64_t cm;
	int shift;

	if ((bits >> 31) != 0 || exp == 0xffu) {
		return false;
	}
	if (exp == 0) {
		*cm_out = 0;               /* zero or subnormal: under a millionth of a metre */
		return true;
	}
	cm = ((uint64_t)(bits & 0x7fffffu) | 0x800000u) * 100;   /* the mantissa, times 100 */
	shift = (int)exp - 127 - 23;
	if (shift >= 0) {
		cm = shift > 20 ? UINT32_MAX : cm << shift;
	} else {
		cm = -shift >= 64 ? 0 : cm >> -shift;
	}
	*cm_out = cm > UINT32_MAX ? UINT32_MAX : (uint32_t)cm;
	return true;
}

/* A fix's age: now minus the modem's UTC of it, in ms. False when there is no UTC, or the difference is not
 * plausible (in the future, or a day or more): the clock may not be set. */
static inline bool
loc_age_ms(uint64_t utc_ms, uint64_t now_ms, uint32_t *age_out)
{
	if (utc_ms == 0 || now_ms < utc_ms || now_ms - utc_ms >= 86400000ull) {
		return false;
	}
	*age_out = (uint32_t)(now_ms - utc_ms);
	return true;
}

#endif /* HAKIOS_LOC_QMI_H */
