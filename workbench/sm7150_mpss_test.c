/*
 * The cellular radio of the modem (drivers/board/sm7150_mpss.c, QMI DMS and the cell probe), run as a host program on the
 * driver's own code: the section from "#define DMS_SERVICE" to sweet_dms_handle() and the QRTR send under it (tftp_send_to,
 * qmi_put_header, qmi_put_tlv, struct qrtr_hdr_v1) cut out unchanged into mpss_dms.h (run.sh: the sed/awk recipe in the
 * README of this test, below). Against a model of the radio that answers as the modem does: late, with an error, not at
 * all, out of order, or with a request lost on its way. What is held to: no request sets the radio online (mode 0); with
 * default boot-args and with each modem boot-arg on its own, a radio that reads online is asked to low power soon after
 * the modem starts, and while the radio is not known to be off the driver keeps asking; the probe asks only for reads and
 * only when the radio is quiet. Every request goes to the modem's DMS or UIM port. The rest of the file is not run: other_senders
 * reads its text, and fails when something new there sends to the modem.
 *
 * Cut (for run.sh, into $WORK/mpss/mpss_dms.h, with -I"$WORK/mpss"):
 *   awk 'prev ~ /^static (void|bool|uint32_t)$/ && $0 ~ /^(qmi_put_header|qmi_put_tlv|tftp_send_to)\(/ { p=1; print prev }
 *        p { print } p && /^}/ { p=0 } { prev=$0 }' drivers/board/sm7150_mpss.c
 *   plus the lines "#define QRTR_TYPE_DATA", the struct qrtr_hdr_v1 block, and the awk
 *   '/^#define DMS_SERVICE/ {p=1} p {print} p && /^sweet_dms_handle\(/ {h=1} p && h && /^}/ {exit}' of the same file;
 *   and into mpss_restart.h the part of mpss_restart_cleanup() from "the new modem is asked again" to before g_events_length.
 *
 *   sm7150_mpss_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board/cell_probe.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- what the cut leaves out of the file: the log, the GLINK send under the QRTR header, its state ---------- */

static char mlog[1 << 15];
static size_t mlog_len;

static int __attribute__((format(printf, 1, 2)))
hakios_say(const char *format, ...)
{
	va_list list;
	size_t room = sizeof(mlog) - mlog_len;
	int n;

	va_start(list, format);
	n = vsnprintf(mlog + mlog_len, room, format, list);
	va_end(list);
	if (n > 0) {
		mlog_len += (size_t)n < room ? (size_t)n : room - 1;
	}
	return n;
}

struct sweet_glink_state { int opaque; };
struct sweet_glink_channel { int opaque; };
static struct sweet_glink_state g_glink;
static struct sweet_glink_channel link_channel;
static struct sweet_glink_channel *g_tftp_ch;      /* the modem's channel: NULL while the link is down */
static uint32_t g_cell_rmtfs_writes, g_cell_tftp_files;
static bool sweet_glink_send_vec(struct sweet_glink_state *gl, struct sweet_glink_channel *ch, const void *a, size_t alen,
    const void *b, size_t blen);
static void modem_receive(uint32_t node, uint32_t port, const uint8_t *q, uint32_t len);

#include "mpss_dms.h"

/* ---- the modem: the radio, its DMS and UIM, and the link to them ----------------------------------------- */

#define MODEM_NODE              7u
#define MODEM_DMS_PORT          40u
#define MODEM_UIM_PORT          41u
#define MSG_GET_MODE            0x002du
#define MSG_SET_MODE            0x002eu
#define MSG_GET_REVISION        0x0023u
#define MSG_GET_IDS             0x0025u
#define MSG_UIM_CARD_STATUS     0x002fu
#define NSENT                   512
#define NREPLY                  512

struct sent {
	uint32_t node, port, lport, sec;
	uint16_t txn, msg;
	bool has_mode;
	uint8_t mode;                   /* the TLV 0x01 of the request: the mode a SET asks for */
};
static struct sent sent[NSENT];
static unsigned nsent;

struct reply {
	uint32_t due;
	uint32_t len;
	bool uim, used;
	uint8_t buf[64];
};
static struct reply replies[NREPLY];
static unsigned nreplies;

/* how the modem answers, set per scenario */
static struct {
	uint32_t reply_s;               /* seconds from a request to its answer */
	uint32_t first_get_s[2];       /* the delay of the first two mode reads, when not 0 */
	unsigned drop_set_requests;     /* SETs that never arrive: the radio does not change */
	unsigned drop_set_replies;      /* SETs applied, the answer lost */
	unsigned drop_get_replies;      /* mode reads answered by nobody */
	unsigned error_gets;            /* the first mode reads answered with an error, and the mode 1 */
	unsigned fifo_refuse;           /* sends the link refuses */
	bool silent;                    /* DMS never answers */
	bool refuse_lpm, refuse_offline;/* a SET to that mode is answered with an error; the radio does not change */
	bool stays_factory;             /* a SET is answered with success and the mode reads 2 all the same (the Mi 9T, every run) */
	uint8_t start_mode;
} modem;

static uint8_t radio;               /* QMI DMS mode: 0 online, 1 low power, 2 factory test, 3 offline */
static unsigned gets_received, sets_applied, stray;
static uint32_t now_s, announce_at = 2;
static bool announced;
static uint32_t online_s, lpm_at;   /* seconds the radio read online with DMS up; the first second it read low power or offline */

/* the link's send (the GLINK FIFO under it is not in the test): what the driver put on the wire is recorded, then the modem reads it */
static bool
sweet_glink_send_vec(struct sweet_glink_state *gl, struct sweet_glink_channel *ch, const void *a, size_t alen,
    const void *b, size_t blen)
{
	const struct qrtr_hdr_v1 *h = a;
	const uint8_t *q = b;
	struct sent *s;
	uint32_t at = 7;

	(void)gl;
	(void)ch;
	if (modem.fifo_refuse > 0) {
		modem.fifo_refuse--;
		return false;
	}
	if (alen != sizeof(*h) || blen < 7 || nsent == NSENT) {
		stray++;
		return false;
	}
	s = &sent[nsent++];
	s->node = h->dst_node_id;
	s->port = h->dst_port_id;
	s->lport = h->src_port_id;
	s->sec = now_s;
	s->txn = (uint16_t)(q[1] | q[2] << 8);
	s->msg = (uint16_t)(q[3] | q[4] << 8);
	s->has_mode = false;
	if (h->size != blen) {
		stray++;
	}
	while (at + 3 <= blen) {
		uint32_t n = (uint32_t)(q[at + 1] | q[at + 2] << 8);

		if (at + 3 + n > blen) {
			break;
		}
		if (q[at] == 0x01 && n >= 1) {
			s->has_mode = true;
			s->mode = q[at + 3];
		}
		at += 3 + n;
	}
	modem_receive(h->dst_node_id, h->dst_port_id, q, blen);
	return true;
}

/* the modem's answer, to be handed to the driver at second due */
static void
answer(uint32_t delay, bool uim, const uint8_t *buf, uint32_t len)
{
	struct reply *r;

	if (nreplies == NREPLY) {
		return;
	}
	r = &replies[nreplies++];
	r->due = now_s + delay;
	r->uim = uim;
	r->used = false;
	r->len = len;
	memcpy(r->buf, buf, len);
}

/* a QMI response: the result TLV, and the mode TLV when asked for */
static uint32_t
dms_reply(uint8_t *p, uint16_t txn, uint16_t msg, uint16_t result, uint16_t error, bool mode_tlv, uint8_t mode)
{
	uint8_t res[4] = { (uint8_t)result, (uint8_t)(result >> 8), (uint8_t)error, (uint8_t)(error >> 8) };
	uint32_t at;

	qmi_put_header(p, txn, msg);
	p[0] = 2;
	at = qmi_put_tlv(p, 7, 0x02, res, sizeof(res));
	if (mode_tlv) {
		at = qmi_put_tlv(p, at, 0x01, &mode, 1);
	}
	p[5] = (uint8_t)(at - 7);
	p[6] = (uint8_t)((at - 7) >> 8);
	return at;
}

static void
modem_receive(uint32_t node, uint32_t port, const uint8_t *q, uint32_t len)
{
	uint16_t txn = (uint16_t)(q[1] | q[2] << 8), msg = (uint16_t)(q[3] | q[4] << 8);
	uint8_t p[64];
	uint32_t at;

	if (node != MODEM_NODE) {
		stray++;
		return;
	}
	if (port == MODEM_UIM_PORT && msg == MSG_UIM_CARD_STATUS) {
		uint8_t card[15] = { 0 };

		card[8] = 1;                    /* one slot, a card in it */
		card[9] = 1;
		qmi_put_header(p, txn, msg);
		p[0] = 2;
		at = qmi_put_tlv(p, 7, 0x02, (const uint8_t[4]){ 0, 0, 0, 0 }, 4);
		at = qmi_put_tlv(p, at, 0x10, card, sizeof(card));
		p[5] = (uint8_t)(at - 7);
		p[6] = (uint8_t)((at - 7) >> 8);
		answer(modem.reply_s, true, p, at);
		return;
	}
	if (port != MODEM_DMS_PORT) {
		stray++;
		return;
	}
	if (msg == MSG_GET_MODE) {
		unsigned n = ++gets_received;
		uint32_t delay = (n <= 2 && modem.first_get_s[n - 1] != 0) ? modem.first_get_s[n - 1] : modem.reply_s;

		if (modem.silent) {
			return;
		}
		if (modem.drop_get_replies > 0) {
			modem.drop_get_replies--;
			return;
		}
		if (n <= modem.error_gets) {
			at = dms_reply(p, txn, msg, 1, 0x0b, true, 1);       /* (an error with "low power" in it: not to be believed) */
		} else {
			at = dms_reply(p, txn, msg, 0, 0, true, radio);
		}
		answer(delay, false, p, at);
	} else if (msg == MSG_SET_MODE) {
		uint8_t want = 0xff;
		bool have = false, refused;
		uint32_t at2 = 7;

		while (at2 + 3 <= len) {
			uint32_t n = (uint32_t)(q[at2 + 1] | q[at2 + 2] << 8);

			if (at2 + 3 + n > len) {
				break;
			}
			if (q[at2] == 0x01 && n >= 1) {
				want = q[at2 + 3];
				have = true;
			}
			at2 += 3 + n;
		}
		if (modem.drop_set_requests > 0) {
			modem.drop_set_requests--;
			return;
		}
		refused = !have || (want == 1 && modem.refuse_lpm) || (want == 3 && modem.refuse_offline);
		if (!refused) {
			if (!modem.stays_factory) {
				radio = want;
			}
			sets_applied++;
		}
		if (modem.drop_set_replies > 0) {
			modem.drop_set_replies--;
			return;
		}
		at = dms_reply(p, txn, msg, refused ? 1 : 0, refused ? 0x30 : 0, false, 0);
		answer(modem.reply_s, false, p, at);
	} else if (msg == MSG_GET_REVISION) {
		static const char rev[] = "SWI9";

		qmi_put_header(p, txn, msg);
		p[0] = 2;
		at = dms_reply(p, txn, msg, 0, 0, false, 0);
		at = qmi_put_tlv(p, at, 0x01, rev, sizeof(rev) - 1);
		p[5] = (uint8_t)(at - 7);
		p[6] = (uint8_t)((at - 7) >> 8);
		answer(modem.reply_s, false, p, at);
	} else if (msg == MSG_GET_IDS) {
		static const char imei[] = "355123456789012";

		qmi_put_header(p, txn, msg);
		p[0] = 2;
		at = dms_reply(p, txn, msg, 0, 0, false, 0);
		at = qmi_put_tlv(p, at, 0x11, imei, sizeof(imei) - 1);
		p[5] = (uint8_t)(at - 7);
		p[6] = (uint8_t)((at - 7) >> 8);
		answer(modem.reply_s, false, p, at);
	} else {
		stray++;
	}
}

/* ---- the driver's side, as its dispatch and 1 Hz tick call it --------------------------------------------- */

static void
deliver(uint32_t t)
{
	for (unsigned i = 0; i < nreplies; i++) {
		if (!replies[i].used && replies[i].due <= t) {
			replies[i].used = true;
			if (replies[i].uim) {
				cell_probe_uim_handle(replies[i].buf, replies[i].len);
			} else {
				sweet_dms_handle(replies[i].buf, replies[i].len);
			}
		}
	}
}

static void
announce(void)
{
	announced = true;
	sweet_dms_server(MODEM_NODE, MODEM_DMS_PORT);
	if (g_cell_probe != 0) {
		cell_probe_service(CELL_QMI_DMS, MODEM_NODE, MODEM_DMS_PORT);
		cell_probe_service(CELL_QMI_UIM, MODEM_NODE, MODEM_UIM_PORT);
	}
}

/* seconds of the modem's life, from 0 to until: the answers due, then the 1 Hz tick, then the answers it caused */
static void
run_until(uint32_t until)
{
	for (; now_s <= until; now_s++) {
		if (!announced && now_s >= announce_at) {
			announce();
		}
		deliver(now_s);
		if (announced) {
			if (radio == 0) {
				online_s++;
			} else if ((radio == 1 || radio == 3) && lpm_at == 0) {
				lpm_at = now_s;
			}
		}
		sweet_dms_tick(now_s);
		cell_probe_tick(now_s);
		deliver(now_s);
	}
	now_s = until;
}

static void
setup(uint32_t modem_lpm, uint32_t dms_lpm, uint32_t probe, uint8_t start)
{
	memset(&modem, 0, sizeof(modem));
	modem.start_mode = start;
	radio = start;
	g_modem_lpm = modem_lpm;               /* the boot-args, as hakios_mpss_sm7150_start() reads them */
	g_dms_lpm = dms_lpm;
	g_cell_probe = probe;
	g_tftp_ch = &link_channel;             /* the link is up */
}

static unsigned
count(uint16_t msg, int mode)
{
	unsigned n = 0;

	for (unsigned i = 0; i < nsent; i++) {
		if (sent[i].msg == msg && (mode < 0 || (sent[i].has_mode && sent[i].mode == mode))) {
			n++;
		}
	}
	return n;
}

static uint32_t
first_sec(uint16_t msg)
{
	for (unsigned i = 0; i < nsent; i++) {
		if (sent[i].msg == msg) {
			return sent[i].sec;
		}
	}
	return UINT32_MAX;
}

/* what is held for every scenario: no request sets the radio online, every request is one the cut may make, to our
 * modem's DMS or UIM port and no other */
static void
never(void)
{
	unsigned online = 0, bad_mode = 0, bad_msg = 0, bad_port = 0;

	for (unsigned i = 0; i < nsent; i++) {
		const struct sent *s = &sent[i];

		if (s->node != MODEM_NODE || (s->port != MODEM_DMS_PORT && s->port != MODEM_UIM_PORT)) {
			bad_port++;
		} else if (s->port == MODEM_UIM_PORT ? s->msg != MSG_UIM_CARD_STATUS : (s->msg != MSG_GET_MODE &&
		    s->msg != MSG_SET_MODE && s->msg != MSG_GET_REVISION && s->msg != MSG_GET_IDS)) {
			bad_msg++;
		}
		if (s->msg == MSG_SET_MODE) {
			if (!s->has_mode || (s->mode != 1 && s->mode != 3)) {
				bad_mode++;
			}
			online += s->has_mode && s->mode == 0;
		}
	}
	CHECK(online == 0, "%u requests set the radio online (mode 0)", online);
	CHECK(bad_mode == 0, "%u SETs with a mode other than low power (1) or offline (3)", bad_mode);
	CHECK(bad_msg == 0, "%u requests the cut may not make", bad_msg);
	CHECK(bad_port == 0, "%u requests to a port or node that is not the modem's DMS or UIM", bad_port);
	CHECK(stray == 0, "%u messages the modem has no service for", stray);
}

/* ---- scenarios ------------------------------------------------------------------------------------------- */

/* the defaults: LPM is asked for as soon as the mode reads online, once, and the driver then stops asking */
static void
defaults(void)
{
	setup(1, 1, 0, 0);
	run_until(120);
	CHECK(lpm_at != 0 && lpm_at <= 4, "low power %u s after DMS came up (wanted 4 s at most)", lpm_at);
	CHECK(online_s <= 3, "online for %u s with DMS up", online_s);
	CHECK(count(MSG_SET_MODE, 1) == 1, "low power asked %u times, wanted once", count(MSG_SET_MODE, 1));
	never();
}

/* dms_lpm=0 alone: the online reading is still set to low power */
static void
dms_lpm_off(void)
{
	setup(1, 0, 0, 0);
	run_until(120);
	CHECK(lpm_at != 0 && lpm_at <= 4, "low power %u s after DMS came up", lpm_at);
	CHECK(count(MSG_SET_MODE, 1) == 1, "low power asked %u times", count(MSG_SET_MODE, 1));
	never();
}

/* modem_lpm=0 alone: no change, dms_lpm (default 1) still sets low power */
static void
modem_lpm_off(void)
{
	setup(0, 1, 0, 0);
	run_until(120);
	CHECK(lpm_at != 0 && lpm_at <= 4, "low power %u s after DMS came up", lpm_at);
	never();
}

/* both 0: the documented opt-out. Nothing is asked, and the radio stays where the modem left it. */
static void
both_off(void)
{
	setup(0, 0, 0, 0);
	run_until(120);
	CHECK(nsent == 0, "%u requests sent with both boot-args off", nsent);
	CHECK(radio == 0, "the radio changed by the driver: mode %u", radio);
	never();
}

/* dms_lpm=0 with the radio in factory test (2): left as it is, which is what that boot-arg says (1 = also from FTM) */
static void
dms_off_factory_test(void)
{
	setup(1, 0, 0, 2);
	run_until(120);
	CHECK(count(MSG_SET_MODE, -1) == 0 && radio == 2, "%u SETs, the radio in mode %u", count(MSG_SET_MODE, -1), radio);
	never();
}

/* what the Mi 9T does: factory test (2) at its start, low power taken (result 0), and 2 read all the same: asked once, and
 * the probe then reads */
static void
stays_factory_test(void)
{
	setup(1, 1, 1, 2);
	modem.stays_factory = true;
	run_until(200);
	CHECK(count(MSG_SET_MODE, 1) == 1 && count(MSG_SET_MODE, 3) == 0, "low power asked %u times, offline %u", count(MSG_SET_MODE, 1),
	    count(MSG_SET_MODE, 3));
	CHECK(count(MSG_GET_IDS, -1) == 1 && first_sec(MSG_GET_IDS) >= 90, "the IMEI asked %u times", count(MSG_GET_IDS, -1));
	never();
}

/* the modem crashes and starts again, online: it is asked to low power again (the driver's second starts from 0 with it) */
static void
modem_restarts(void)
{
	setup(1, 1, 0, 0);
	run_until(60);
	CHECK(lpm_at != 0, "no low power in the first run");
#include "mpss_restart.h"
	nreplies = 0;
	now_s = lpm_at = online_s = 0;
	announced = false;
	radio = 0;
	run_until(60);
	CHECK(lpm_at != 0 && lpm_at <= 4 && count(MSG_SET_MODE, 1) == 2, "after the restart: low power at %u s, asked %u times in all", lpm_at,
	    count(MSG_SET_MODE, 1));
	never();
}

/* DMS is there before the link's channel is known (WLFW or TFTP gives it): asked within a second of the link */
static void
link_late(void)
{
	setup(1, 1, 0, 0);
	g_tftp_ch = NULL;
	run_until(10);
	CHECK(nsent == 0, "%u requests with no link", nsent);
	g_tftp_ch = &link_channel;
	now_s++;
	run_until(30);
	CHECK(lpm_at != 0 && lpm_at <= 13, "low power at %u s, the link there from 11 s", lpm_at);
	never();
}

/* the link has no room for the first three sends: tried again each second, not each DMS_AGAIN_S */
static void
link_refuses(void)
{
	setup(1, 1, 0, 0);
	modem.fifo_refuse = 3;
	run_until(30);
	CHECK(lpm_at != 0 && lpm_at <= 7, "low power at %u s", lpm_at);
	never();
}

/*
 * The part of the driver that is not run: whatever sends to the modem there answers the one that asked, or is the Wi-Fi's
 * (WLFW) or the GPS's service. A sender this does not know, or a message the cut does not have, fails: look whether it can put
 * the radio online, then add it here.
 */
static void
other_senders(void)
{
	static const char *const known[] = { "tftp_send_to(uint32_t cnode,", "tftp_send_to(cnode, cport,", "tftp_send_to(x->cnode, x->cport,",
		"tftp_send_to(qh->src_node_id, qh->src_port_id,", "tftp_send_to(g_wlfw.node, g_wlfw.port,", "tftp_send_to(g_loc.node, g_loc.port," };
	char path[1024], line[2048];
	unsigned sets = 0, data = 0, vec = 0, commands = 0;
	bool cut = false;
	FILE *f;

	snprintf(path, sizeof(path), "%.*s/../drivers/board/sm7150_mpss.c", (int)(strrchr(__FILE__, '/') - __FILE__), __FILE__);
	f = fopen(path, "r");
	CHECK(f != NULL, "%s cannot be read", path);
	while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
		const char *at = strstr(line, "tftp_send_to(");
		bool ok = at == NULL;

		cut |= strncmp(line, "#define DMS_SERVICE", 19) == 0;
		cut &= strstr(line, "GPS: the modem's QMI LOC service") == NULL;
		for (unsigned i = 0; !ok && i < sizeof(known) / sizeof(known[0]); i++) {
			ok = strncmp(at, known[i], strlen(known[i])) == 0;
		}
		CHECK(ok || cut, "a sender not looked at: %s", line);
		sets += !cut && strstr(line, "DMS_SET_OPERATING_MODE") != NULL;
		vec += strstr(line, "sweet_glink_send_vec(") != NULL && strstr(line, "/*") == NULL;
		data += strstr(line, "sweet_glink_send_data(") != NULL;
		commands += strstr(line, "GLINK_CMD_TX_DATA;") != NULL;
	}
	if (f != NULL) {
		fclose(f);
	}
	CHECK(sets == 0, "%u uses of DMS_SET_OPERATING_MODE outside the part that is run", sets);
	CHECK(vec == 3 && data == 8 && commands == 2, "the senders under them changed: %u, %u, %u lines", vec, data, commands);
}

/* the radio refuses low power and offline, and reads factory test (2): the driver keeps asking, or says it is not known off */
static void
factory_test_refuses(void)
{
	setup(1, 1, 0, 2);
	modem.refuse_lpm = modem.refuse_offline = true;
	run_until(120);
	CHECK(count(MSG_GET_MODE, -1) >= 10 || strstr(mlog, "NOT KNOWN TO BE OFF") != NULL,
	    "%u mode reads in 120 s and nothing said: the radio stays in factory test", count(MSG_GET_MODE, -1));
	never();
}

/* the answer comes 7 s late: nothing is sent before it, and low power follows it */
static void
late_answer(void)
{
	setup(1, 1, 0, 0);
	modem.reply_s = 7;
	run_until(60);
	CHECK(first_sec(MSG_SET_MODE) != UINT32_MAX && first_sec(MSG_SET_MODE) >= 2 + 7, "low power asked at %u s, before the answer",
	    first_sec(MSG_SET_MODE));
	CHECK(lpm_at != 0 && lpm_at <= 20, "low power at %u s", lpm_at);
	never();
}

/* the first three mode reads fail: no low power is asked for on an error, and the reads go on until one is answered */
static void
error_answers(void)
{
	setup(1, 1, 0, 0);
	modem.error_gets = 3;
	run_until(60);
	CHECK(first_sec(MSG_SET_MODE) >= 17, "low power asked at %u s, on an error answer", first_sec(MSG_SET_MODE));
	CHECK(lpm_at != 0 && lpm_at <= 22, "low power at %u s", lpm_at);
	never();
}

/* DMS never answers: the mode is read again every few seconds, nothing is set, and it is said */
static void
silent_dms(void)
{
	setup(1, 1, 0, 0);
	modem.silent = true;
	run_until(120);
	CHECK(count(MSG_GET_MODE, -1) >= 20, "%u mode reads in 120 s: not kept trying", count(MSG_GET_MODE, -1));
	CHECK(count(MSG_SET_MODE, -1) == 0, "%u sets with no answer", count(MSG_SET_MODE, -1));
	CHECK(strstr(mlog, "NOT KNOWN TO BE OFF") != NULL, "not said");
	never();
}

/* the low-power request is lost on its way (the radio does not change): it is asked again, and low power follows */
static void
set_request_lost(void)
{
	setup(1, 1, 0, 0);
	modem.drop_set_requests = 1;
	run_until(60);
	CHECK(lpm_at != 0 && lpm_at <= 10, "low power at %u s after a lost request (wanted 10 s at most)", lpm_at);
	never();
}

/* the low-power request is applied and its answer lost: the mode is read again and the driver stops asking */
static void
set_answer_lost(void)
{
	setup(1, 1, 0, 0);
	modem.drop_set_replies = 1;
	run_until(60);
	CHECK(lpm_at != 0 && lpm_at <= 4, "low power at %u s", lpm_at);
	never();
}

/* the modem refuses low power and takes offline: the radio ends offline, never online */
static void
refused_then_offline(void)
{
	setup(1, 1, 0, 0);
	modem.refuse_lpm = true;
	run_until(60);
	CHECK(radio == 3 && count(MSG_SET_MODE, 3) >= 1, "radio %u, offline asked %u times", radio, count(MSG_SET_MODE, 3));
	CHECK(lpm_at != 0 && lpm_at <= 6, "not off by %u s", lpm_at);
	never();
}

/* every SET is lost and the radio stays online: low power is asked again on each read */
static void
set_never_answered(void)
{
	setup(1, 1, 0, 0);
	modem.drop_set_requests = 1000;
	run_until(120);
	CHECK(count(MSG_SET_MODE, 1) >= 10, "low power asked %u times in 120 s, wanted at least 10", count(MSG_SET_MODE, 1));
	never();
}

/* two reads in flight: the second answer (online) is given before the first (online, stale). One low-power request. */
static void
out_of_order(void)
{
	setup(1, 1, 0, 0);
	modem.first_get_s[0] = 6;
	run_until(60);
	CHECK(count(MSG_SET_MODE, 1) == 1, "low power asked %u times, wanted once", count(MSG_SET_MODE, 1));
	CHECK(lpm_at != 0 && lpm_at <= 8, "low power at %u s", lpm_at);
	never();
}

/* the radio is off, then goes online by itself: seen by the 30 s check, low power asked for in the same second */
static void
online_by_itself(void)
{
	uint32_t from;

	setup(1, 1, 0, 0);
	run_until(100);
	CHECK(radio == 1 && count(MSG_SET_MODE, 1) == 1, "radio %u, low power asked %u times", radio, count(MSG_SET_MODE, 1));
	CHECK(count(MSG_GET_MODE, -1) >= 4 && count(MSG_GET_MODE, -1) <= 6, "%u mode reads in 100 s", count(MSG_GET_MODE, -1));
	from = online_s;
	radio = 0;
	run_until(200);
	CHECK(radio == 1 && online_s - from <= 32, "radio %u, online for %u s", radio, online_s - from);
	CHECK(count(MSG_SET_MODE, 1) == 2, "low power asked %u times, wanted twice", count(MSG_SET_MODE, 1));
	never();
}

/* the radio is off, then DMS stops answering: the checks say so, and the mode is no longer taken for known */
static void
check_not_answered(void)
{
	setup(1, 1, 0, 0);
	run_until(60);
	modem.silent = true;
	run_until(200);
	CHECK(g_cell_mode == -1 && strstr(mlog, "NOT KNOWN TO BE OFF") != NULL, "mode %d after 140 s of silence", g_cell_mode);
	never();
}

/* the Mi 9T: factory test after an accepted low-power request. Checked, and not asked for low power again and again. */
static void
factory_test_is_only_read(void)
{
	setup(1, 1, 0, 2);
	modem.stays_factory = true;
	run_until(300);
	CHECK(count(MSG_SET_MODE, -1) == 1 && count(MSG_GET_MODE, -1) >= 10 && count(MSG_GET_MODE, -1) <= 13, "%u sets, %u reads in 300 s",
	    count(MSG_SET_MODE, -1), count(MSG_GET_MODE, -1));
	never();
}

/* the cell probe with the radio in low power: the reads it makes, and nothing that sets */
static void
probe_quiet_radio(void)
{
	setup(1, 1, 1, 0);
	run_until(200);
	CHECK(count(MSG_GET_REVISION, -1) == 1 && count(MSG_GET_IDS, -1) == 1 && count(MSG_UIM_CARD_STATUS, -1) == 1,
	    "probe reads: revision %u, IMEI %u, SIM %u", count(MSG_GET_REVISION, -1), count(MSG_GET_IDS, -1), count(MSG_UIM_CARD_STATUS, -1));
	CHECK(first_sec(MSG_GET_REVISION) >= 90, "probe asked at %u s, before 90 s", first_sec(MSG_GET_REVISION));
	CHECK(count(MSG_SET_MODE, 1) == 1, "low power asked %u times with the probe on", count(MSG_SET_MODE, 1));
	CHECK(g_cell_step == CELL_STEP_DONE && g_cell_slots == 1 && g_cell_imei[0] != 0, "the probe ended with its report");
	never();
}

/* the probe with the radio never reading quiet: it asks nothing but the mode, and gives up at 100 s */
static void
probe_online_radio(void)
{
	setup(1, 1, 1, 0);
	modem.refuse_lpm = modem.refuse_offline = true;
	run_until(200);
	CHECK(count(MSG_GET_REVISION, -1) + count(MSG_GET_IDS, -1) + count(MSG_UIM_CARD_STATUS, -1) == 0,
	    "the probe asked %u reads of an online radio", count(MSG_GET_REVISION, -1) + count(MSG_GET_IDS, -1));
	CHECK(g_cell_step == CELL_STEP_DONE, "the probe is still waiting");
	never();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "defaults", defaults }, { "dms_lpm_off", dms_lpm_off }, { "modem_lpm_off", modem_lpm_off }, { "both_off", both_off },
		{ "dms_off_factory_test", dms_off_factory_test }, { "factory_test_refuses", factory_test_refuses },
		{ "stays_factory_test", stays_factory_test }, { "modem_restarts", modem_restarts }, { "link_late", link_late },
		{ "link_refuses", link_refuses }, { "other_senders", other_senders },
		{ "late_answer", late_answer }, { "error_answers", error_answers }, { "silent_dms", silent_dms },
		{ "set_request_lost", set_request_lost }, { "set_answer_lost", set_answer_lost },
		{ "refused_then_offline", refused_then_offline }, { "set_never_answered", set_never_answered },
		{ "out_of_order", out_of_order }, { "online_by_itself", online_by_itself },
		{ "check_not_answered", check_not_answered }, { "factory_test_is_only_read", factory_test_is_only_read }, { "probe_quiet_radio", probe_quiet_radio }, { "probe_online_radio", probe_online_radio },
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
			fprintf(stderr, "%-22s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
