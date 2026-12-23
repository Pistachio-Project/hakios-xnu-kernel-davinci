/*
 * The battery, read from the PMIC itself (Qualcomm's fuel gauge "QGauge" and its SMB5 charger), and handed to the
 * power source Darwin reads in place of the snapshot Qualcomm's UEFI took before the kernel started: that one never
 * changes (a 4-minute run read 98%, 4302 mV, -84 mA and 35 C thirty-seven times), so iOS showed a percentage and a
 * charge state that were frozen. The boot-arg battery_native turns it on (below): to hand the PMIC's figures to iOS, or only
 * to look. battery.c does the handing over (hakios_battery_report_source()); this file reads, and works out what is to be said.
 *
 * THIS FILE ONLY READS (the temperature's measurement, which takes a write to the ADC, is board/pmic_adc.c's). (The one write to the charger, chg_hold=1's USB input suspend, is board/chg_hold.c's.) No charger register, no fuel gauge register and no SDAM byte is written: no charging
 * configuration, no hold bit, no ADC request. Only the arbiter's command word, which a read of the observer needs, is
 * written (hakios_spmi_read()); this file never names hakios_spmi_write() or hakios_spmi_map_write()
 * (workbench/battery_pmic_test.c looks, and checks that no peripheral was written to).
 *
 * Where: the board file's qgauge { peripheral, sdam } and charger { base } (slave << 8 | the high byte of the
 * registers), and rtc { }. The PM6150 of the Mi 9T: QG 0x048, its SDAM 0x0b6, SMB5 blocks CHGR 0x010, DCDC 0x011,
 * BATIF 0x012, USBIN 0x013, DCIN 0x014, TYPEC 0x015, MISC 0x016.
 *
 * What is read (Linux msm-4.14 qg-reg.h, qg-sdam.c, qg-util.c, smb5-reg.h; the Mi 9T's kernel is that of the
 * Xiaomi sm6150 tree):
 *   QG    0x04/0x05 type 0x0D, subtype 3 or 4; 0x08/0x09 status 1 (bit 7 QG_OK, bit 0 battery present) and 2; 0x70 the
 *         open-circuit voltage at the PMIC's power-on; 0xC0 the voltage and 0xC6 the current of the moment
 *   SDAM  what Android's gauge driver last saved: 0x04 type 0x2E; 0x46 valid, 0x47 the charge (whole percent), 0x48
 *         the temperature (tenths of a degree), 0x4A the cell's resistance, 0x54 the PMIC clock then, 0x58 the cycle
 *         buckets, 0x68 the capacity it learnt, 0x80 the magic 0x12345678
 *   CHGR  0x06 the charger's state (0 inhibit, 1 trickle, 2 pre, 3 fast, 4 taper, 5 terminate, 6 pause, 7 disable)
 *   DCDC  0x08 the input current limit in force (50 mA a step), 0x0B the power path
 *   BATIF 0x10 the battery interface's real-time status (bits 4 and 5: the thermistor or the cell not there)
 *   USBIN 0x10 the real-time status (bit 4: plugged in), 0x07..0x09 the kind of charger found
 *   TYPEC 0x09..0x0B the cable
 *   RTC   0x48 the clock's count (as board/rtc.c reads it), for how old Android's saved figures are
 *
 * The charge, by board/battery_soc_core.h: it starts at Android's saved figure if the voltage agrees with it (else at
 * the firmware's snapshot if that does, else at what the voltage says), the current is integrated once a second
 * (coulomb counting), and the voltage pulls the count back slowly where the cell's curve is steep enough to be believed.
 * The battery's temperature is measured at every look by board/pmic_adc.c where the board file names the ADC (qgauge { adc }).
 * Where it does not, or TEMP_LOST looks in a row had no answer, what is said is the best known, the snapshot's or
 * Android's saved one, and iOS's guard for the flashlight is told it is not live (battery.c): the light stays off.
 *
 * Boot-args:
 *   battery_native=1       (default since 2026-12-12, runs sens1/wifi4) iOS is given the PMIC's battery and charger state; 2 looks
 *                          only (logs, gives nothing); 0 off (the loader's snapshot, as before). A board with no qgauge { } falls back.
 *                          Any failed check, or readings that stop, hand iOS back to the loader's snapshot, and say so.
 *   battery_native_log=N   a line to the log every N seconds (default 5, the period of a look); 0 none after the first.
 *   battery_native_r_mohm=N  the cell's and its path's resistance, milliohms, for the voltage's reading under a load (default: the one Android
 *                          saved, else 80).
 *   battery_native_nosdam=1  Android's saved figures are not used (the charge starts from the snapshot or the voltage).
 *   battery_native_temp=1  a test's: a temperature that is NOT live, the frozen one of the start, is given to the flashlight's guard as if
 *                          it were. The guard's limit then means nothing. Not for use.
 *
 * Lines: "battery: native: ..." at the start (what was read and the start's reasons), and one every look:
 *   battery: native: SOC=97.4% (coulomb) V=4263 mV I=312 mA (discharge +) T=35.0 C (uefi) charger=taper ext=1 usb=2 ...
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>        /* hakios_spmi_lock(), hakios_battery_report_source() */
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(true)

/* chg_hold=1 (board/chg_hold.c, which writes; this file never does): each look's averages, and the start once the charger is known */
extern void hakios_chg_hold_window(int avg_uv, int avg_ua, unsigned window_ms, int soc_tenths, int t_dc, bool plugged);
extern void hakios_chg_hold_init(void);
/* board/pmic_adc.c: the battery's temperature measured now, tenths of a degree; false: not known */
extern bool hakios_pmic_adc_battery(int *dc);

#include "mmio.h"
#include "spmi.h"
#include "battery_core.h"
#include "battery_soc_core.h"

#define REG_TYPE                0x04
#define QG_TYPE                 0x0D
#define QG_STATUS1              0x08
#define QG_OK_BIT               0x80
#define QG_PRESENT_BIT          0x01
#define QG_S7_PON_OCV           0x70
#define QG_LAST_ADC_V           0xC0
#define QG_LAST_BURST_AVG_I     0xC6
#define SDAM_TYPE               0x2E
#define SDAM_FIRST              0x46            /* valid, soc, temp, rbat, ocv, ibat, time, cycles, capacity: 0x46 .. 0x6d */
#define SDAM_BYTES              40
#define SDAM_MAGIC_REG          0x80
#define SDAM_MAGIC              0x12345678u
#define RTC_REG_SUBTYPE         0x05
#define RTC_SUBTYPE_RW          0x01
#define RTC_REG_CTRL            0x46
#define RTC_REG_COUNT           0x48

#define SAMPLE_MS               1000
#define TEMP_LOST               3               /* looks without a temperature before the last one is no longer live (15 s) */
#define LOOK_MS                 5000
#define SAMPLE_LONGEST_MS       5000            /* a thread that was not run for longer counts for this much */
#define BAD_LOOKS               3               /* samples in a row that fail before the source is given up */
#define GOOD_AGAIN              5               /* ... and that are good before it is taken again */
#define SDAM_FRESH_S            (6 * 3600)
#define V_LEAST_UV              2500000
#define V_MOST_UV               4600000

enum { B_CHGR, B_DCDC, B_BATIF, B_USBIN, B_DCIN, B_TYPEC, B_MISC, B_COUNT };

struct blk {
	uint16_t id;                    /* slave << 8 | the high byte */
	uint32_t channel;
	const char *what;
	uint8_t type, subtype;
	bool found, ok;
};

static struct hakios_spmi arb;
static struct blk qg = { .what = "QGauge" }, sdam_blk = { .what = "the gauge's SDAM" }, rtc_blk = { .what = "the PMIC's RTC" };
static struct blk chg[B_COUNT] = {
	[B_CHGR] = { .what = "CHGR" }, [B_DCDC] = { .what = "DCDC" }, [B_BATIF] = { .what = "BATIF" }, [B_USBIN] = { .what = "USBIN" },
	[B_DCIN] = { .what = "DCIN" }, [B_TYPEC] = { .what = "TYPEC" }, [B_MISC] = { .what = "MISC" },
};
static uint32_t i_lsb_nua;              /* nanoamperes per raw step of the gauge's current */

/* what the sysctls say: kern.hakios.battery_native_* */
static int native_state;                /* 0 off, 1 gives iOS the battery, 2 looks only, 3 asked for and not usable (the loader's snapshot stays) */
static int native_method;               /* how the charge was last settled: 0 Android's saved figure, 1 the snapshot's, 2 the count, 3 the voltage, 4 the charger's word */
static int native_charger = -1;         /* the charger's state (CHG_*), -1 not read */

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_native_state, CTLFLAG_RD | CTLFLAG_LOCKED, &native_state, 0,
    "0 battery_native off, 1 iOS is given the PMIC's battery, 2 looks only, 3 asked for and not usable");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_native_method, CTLFLAG_RD | CTLFLAG_LOCKED, &native_method, 0,
    "how the charge was last settled: 0 Android's saved figure, 1 the firmware's snapshot, 2 the current's count, 3 the voltage, 4 the charger said full");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_native_charger, CTLFLAG_RD | CTLFLAG_LOCKED, &native_charger, 0,
    "the charger's state: 0 inhibit, 1 trickle, 2 pre, 3 fast, 4 taper, 5 terminate, 6 pause, 7 disable; -1 not read");

static const char *
blk_read(const struct blk *b, uint8_t reg, uint8_t *bytes, uint32_t n)
{
	const char *problem;

	hakios_spmi_lock();
	problem = hakios_spmi_read(hakios_spmi_observer(&arb, b->channel), reg, bytes, n);
	hakios_spmi_unlock();
	return problem;
}

/* N (to 8) registers read until two reads in a row agree (stands in for the hold bit Linux sets, which is a write) */
static const char *
blk_stable(const struct blk *b, uint8_t reg, uint8_t *out, uint32_t n)
{
	uint8_t first[8];

	for (int tries = 0; tries < 4; tries++) {
		const char *problem = blk_read(b, reg, first, n);

		if (problem == NULL) {
			problem = blk_read(b, reg, out, n);
		}
		if (problem != NULL) {
			return problem;
		}
		if (memcmp(first, out, n) == 0) {
			return NULL;
		}
	}
	return NULL;    /* (a value that kept moving: the last read is taken) */
}

/* The channel of the block: the first, unless a later one is this system's (as rtc.c and buttons.c choose). */
static bool
blk_find(struct blk *b, uint16_t id)
{
	b->id = id;
	b->found = false;
	for (uint32_t n = 0; n < arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&arb, n)) != id) {
			continue;
		}
		if (!b->found || hakios_spmi_channel_owner(&arb, n) == arb.system) {
			b->found = true;
			b->channel = n;
		}
	}
	return b->found;
}

/* ---- Android's saved state ------------------------------------------------------------------------------- */

struct sdam {
	bool ok;                        /* type, magic and valid flag all as Android leaves them */
	unsigned valid, soc;
	int temp_dc, rbat_mohm, learned_mah, cycles;
	uint32_t time;
	const char *why;                /* what is wrong with it, if not ok */
};

static uint32_t
le(const uint8_t *p, unsigned n)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < n; i++) {
		v |= (uint32_t)p[i] << (8 * i);
	}
	return v;
}

static void
sdam_load(struct sdam *s)
{
	uint8_t kind, raw[SDAM_BYTES], magic[4];
	uint32_t sum = 0;

	memset(s, 0, sizeof(*s));
	if (!sdam_blk.ok) {
		s->why = "no SDAM block";
		return;
	}
	if (blk_read(&sdam_blk, REG_TYPE, &kind, 1) != NULL) {
		s->why = "unreadable";
		return;
	}
	if (kind != SDAM_TYPE) {
		s->why = "not an SDAM block";
		return;
	}
	for (unsigned off = 0; off < SDAM_BYTES; off += 8) {
		if (blk_stable(&sdam_blk, (uint8_t)(SDAM_FIRST + off), raw + off, 8) != NULL) {
			s->why = "unreadable";
			return;
		}
	}
	if (blk_stable(&sdam_blk, SDAM_MAGIC_REG, magic, 4) != NULL) {
		s->why = "unreadable";
		return;
	}
	s->valid = raw[0];
	s->soc = raw[1];
	s->temp_dc = (int16_t)le(raw + 2, 2);
	s->rbat_mohm = (int)le(raw + 4, 2);
	s->time = le(raw + (0x54 - SDAM_FIRST), 4);
	for (unsigned i = 0; i < 8; i++) {
		sum += le(raw + (0x58 - SDAM_FIRST) + 2 * i, 2);
	}
	s->cycles = (int)(sum / 8);
	s->learned_mah = (int16_t)le(raw + (0x68 - SDAM_FIRST), 2);
	if (le(magic, 4) != SDAM_MAGIC) {
		s->why = "its magic is not Android's";
	} else if (s->valid != 1) {
		s->why = "Android did not mark it valid";
	} else if (s->soc > 100) {
		s->why = "its charge is over 100%";
	} else {
		s->ok = true;
	}
}

/* the PMIC clock's count, as board/rtc.c reads it (a carry out of the low byte caught): false if it cannot be */
static bool
rtc_count(uint32_t *seconds)
{
	uint8_t kind[2], control, b[4], again;

	if (!rtc_blk.ok || blk_read(&rtc_blk, REG_TYPE, kind, 2) != NULL || kind[1] != RTC_SUBTYPE_RW ||
	    blk_read(&rtc_blk, RTC_REG_CTRL, &control, 1) != NULL || !(control & 0x80) ||
	    blk_read(&rtc_blk, RTC_REG_COUNT, b, 4) != NULL || blk_read(&rtc_blk, RTC_REG_COUNT, &again, 1) != NULL) {
		return false;
	}
	if (again < b[0] && blk_read(&rtc_blk, RTC_REG_COUNT, b, 4) != NULL) {
		return false;
	}
	*seconds = le(b, 4);
	return true;
}

/* ---- the gauge ------------------------------------------------------------------------------------------- */

/* the voltage and the current of the moment: false for what the gauge cannot mean (a reset word, a voltage no cell has) */
static bool
qg_sample(int *uv, int *ua)
{
	uint8_t v[2], i[2];
	uint32_t vraw;
	int16_t iraw;
	long long volts;

	if (blk_stable(&qg, QG_LAST_ADC_V, v, 2) != NULL || blk_stable(&qg, QG_LAST_BURST_AVG_I, i, 2) != NULL) {
		return false;
	}
	vraw = le(v, 2);
	iraw = (int16_t)le(i, 2);
	if (vraw == 0 || vraw == 0x8000 || vraw == 0xffff) {
		return false;
	}
	volts = (long long)vraw * 194637 / 1000;
	if (volts < V_LEAST_UV || volts > V_MOST_UV) {
		return false;
	}
	*uv = (int)volts;
	*ua = (int)((long long)iraw * i_lsb_nua / 1000);
	if (*ua > BAT_MOST_MA * 1000 || *ua < -BAT_MOST_MA * 1000) {
		return false;
	}
	return true;
}

/* ---- the charger ----------------------------------------------------------------------------------------- */

struct chgr {
	int state;                      /* CHG_* */
	unsigned status2, aicl, path, usbin, apsd_status, apsd_result, qc, batif, typec_sm, typec_misc;
	bool have_batif, have_typec;
	bool external, suspended, attached;
};

static bool
chgr_read(struct chgr *c)
{
	uint8_t b[3];

	memset(c, 0, sizeof(*c));
	if (blk_read(&chg[B_CHGR], 0x06, b, 2) != NULL) {
		return false;
	}
	c->state = b[0] & 7;
	c->status2 = b[1];
	if (blk_read(&chg[B_DCDC], 0x08, b, 1) != NULL) {
		return false;
	}
	c->aicl = b[0];
	if (blk_read(&chg[B_DCDC], 0x0B, b, 1) != NULL) {
		return false;
	}
	c->path = b[0];
	if (blk_read(&chg[B_USBIN], 0x10, b, 1) != NULL) {
		return false;
	}
	c->usbin = b[0];
	if (blk_read(&chg[B_USBIN], 0x07, b, 3) != NULL) {
		return false;
	}
	c->apsd_status = b[0];
	c->apsd_result = b[1] & 0x7f;
	c->qc = b[2];
	if (chg[B_BATIF].ok && blk_read(&chg[B_BATIF], 0x10, b, 1) == NULL) {
		c->batif = b[0];
		c->have_batif = true;
	}
	if (chg[B_TYPEC].ok && blk_read(&chg[B_TYPEC], 0x09, b, 3) == NULL) {
		c->typec_sm = b[0];
		c->typec_misc = b[2];
		c->have_typec = true;
		c->attached = (b[0] & 0x20) != 0 || (b[2] & 0x01) != 0;
	}
	c->suspended = (c->path & 0x40) != 0;
	/* Android's usb_present is the plug-in bit of USBIN; its usb_online the power path using USBIN with a valid input */
	c->external = (c->usbin & 0x10) != 0 || ((c->path & 0x10) != 0 && (c->path & 0x01) != 0);
	return true;
}

static const char *
chg_state_name(int state)
{
	static const char *const names[] = { "inhibit", "trickle", "pre", "fast", "taper", "terminate", "pause", "disable" };

	return state >= 0 && state < 8 ? names[state] : "none";
}

/* Linux's POWER_SUPPLY_USB_TYPE_*, as board/BoardBattery.cpp reads it: 1 a computer's port, 2 a charger, 3 a charging port, 5 Type-C */
static int
chgr_usb_type(const struct chgr *c)
{
	if (!c->external) {
		return 0;
	}
	if (c->apsd_result & (0x08 | 0x20 | 0x40)) {
		return 2;
	}
	if (c->apsd_result & 0x04) {
		return 3;
	}
	if (c->apsd_result & (0x01 | 0x02)) {
		return 1;
	}
	return c->attached ? 5 : 0;
}

/* ---- what is kept between looks -------------------------------------------------------------------------- */

static struct {
	uint32_t mode;                  /* battery_native: 1 gives, 2 looks */
	uint32_t log_s;
	struct bsoc soc;
	int shown_tenths;               /* what iOS is shown (-1: nothing yet) */
	int t_dc;                       /* the best known temperature */
	const char *t_src;
	int r_mohm;
	int learned_mah, cycles;
	int ref_ppm;                    /* where the count was last settled, for telling the count's work from the start's */
	int method;
	int v30_uv;                     /* the voltage averaged over about 30 s */
	bool charger_ok, ext_l1_prev;
	bool reporting;                 /* iOS is given what is read (else it is the loader's snapshot) */
	bool temp_forced;               /* battery_native_temp=1 */
	unsigned temp_missed;           /* looks in a row without a measured temperature */
	unsigned bad, good, fault_looks;
	unsigned long long looks, failures;
	unsigned since_log_ms;
} st = { .shown_tenths = -1, .temp_missed = TEMP_LOST };

/* a temperature a cell can have (battery.c's own limits) */
static int
plausible_c(int c)
{
	return c >= -40 && c <= 100;
}

/* the temperature measured now, if it can be; the last one stays what is best known */
static void
measure_temperature(void)
{
	int dc;

	if (hakios_pmic_adc_battery(&dc)) {
		st.t_dc = dc;
		st.t_src = "adc";
		st.temp_missed = 0;
	} else if (st.temp_missed < TEMP_LOST && ++st.temp_missed == TEMP_LOST) {
		st.t_src = "adc, lost";
		say("battery: native: no temperature in %d looks: the last one is kept, and not given as live\n", TEMP_LOST);
	}
}

/* one look: the window's averages of the gauge, the charger read, the figure worked out and handed on */
static bool
look(long long sum_uv, long long sum_ua, unsigned samples, unsigned window_ms)
{
	const int avg_uv = (int)(sum_uv / samples), avg_ua = (int)(sum_ua / samples), avg_ma = avg_ua / 1000;
	struct hakios_battery_state state;
	struct chgr c;
	uint8_t status1 = QG_OK_BIT | QG_PRESENT_BIT;
	bool have_chg = false, present = true, full = false, snapped = false, external, gaining;
	int ppm_o = 0, weight = 0, ocv_uv, est, limited, charge_state = -1;

	st.looks++;
	measure_temperature();
	if (st.charger_ok) {
		have_chg = chgr_read(&c);
		if (!have_chg) {
			st.failures++;
		}
	}
	if (blk_read(&qg, QG_STATUS1, &status1, 1) != NULL) {
		status1 = QG_OK_BIT | QG_PRESENT_BIT;   /* (not read: nothing is said of it) */
	}
	if (!(status1 & QG_PRESENT_BIT)) {
		if (have_chg && c.have_batif && (c.batif & 0x30)) {
			present = false;
		} else {
			st.failures++;          /* the gauge says no cell and nothing else agrees: a fault of the source, not news */
			return false;
		}
	}
	if (have_chg) {
		external = c.external;
		charge_state = c.state;
	} else {
		/* no charger blocks: the current says it (two looks in a row, 10 s, into the battery) */
		const bool into = avg_ma < BAT_GAINING_MA;

		external = into && st.ext_l1_prev;
		st.ext_l1_prev = into;
	}
	gaining = external && avg_ma < BAT_GAINING_MA;
	if (charge_state >= 0) {
		native_charger = charge_state;
		full = external && bsoc_charger_full(charge_state, st.shown_tenths, avg_ua, avg_uv);
	}
	/* the voltage's word of the charge, where it can be believed: a load that is not heavy, a voltage inside the cell's range */
	if (avg_ma >= -1500 && avg_ma <= 1500 && avg_uv >= 3450000 && avg_uv <= BSOC_FULL_UV) {
		ocv_uv = avg_uv + (int)((long long)avg_ua * st.r_mohm / 1000);
		ppm_o = bsoc_ppm_at(ocv_uv, st.t_dc, avg_ma < BAT_GAINING_MA);
		weight = bsoc_weight(ocv_uv, st.t_dc, avg_ma < BAT_GAINING_MA);
		if (avg_ma > 500 || avg_ma < BAT_GAINING_MA) {
			/*
			 * (a snap to the voltage's figure only at a light load and not while charging: under more, the cell's own drop
			 * beyond the resistance's, 50 mV or more, is 15 points in the curve's flat middle; the slow pull goes on)
			 */
			st.soc.gap_ms = 0;
		}
		if (bsoc_pull(&st.soc, ppm_o, weight, window_ms)) {
			snapped = true;
			st.ref_ppm = st.soc.ppm;
			st.method = 3;
		}
	}
	if (full) {
		st.soc.ppm = BSOC_FULL_PPM;
		st.soc.residual = 0;
		st.ref_ppm = st.soc.ppm;
		st.method = 4;
	} else if (!snapped && st.method < 2 && (st.soc.ppm - st.ref_ppm > 5000 || st.ref_ppm - st.soc.ppm > 5000)) {
		st.method = 2;
	}
	native_method = st.method;
	est = st.soc.ppm / 1000;
	limited = bsoc_limit_tenths(est, st.shown_tenths, st.v30_uv / 1000, full);
	/* (full counts as gaining: a charger that terminated puts no current into the cell, and 99% would never become 100) */
	st.shown_tenths = bat_shown_tenths(st.shown_tenths, limited, gaining || full);

	memset(&state, 0, sizeof(state));
	state.size = sizeof(state);
	state.percent_hundredths = st.shown_tenths * 10;
	state.voltage_uv = avg_uv;
	state.current_ua = -avg_ua;
	state.temperature_hundredths = st.t_dc * 10;
	state.present = present;
	state.external = external;
	state.status = bsoc_status(external, charge_state, gaining, full);
	state.full_uah = bsoc_fcc_mah(st.learned_mah, st.t_dc, 0) * 1000;
	state.design_uah = BATP_DESIGN_MAH * 1000;
	state.cycles = st.cycles;
	if (have_chg) {
		state.usb_type = chgr_usb_type(&c);
		state.usb_current_ua = external ? (int)c.aicl * 50000 : 0;
		state.usb_voltage_uv = !external ? 0 : (c.qc & 0x04) ? 12000000 : (c.qc & 0x02) ? 9000000 : 5000000;
	}
	if (st.reporting && st.mode == 1) {
		hakios_battery_report_source(&state, HAKIOS_BATTERY_SOURCE_PMIC, st.temp_forced || st.temp_missed < TEMP_LOST);
	}
	st.since_log_ms += window_ms;
	if (st.log_s != 0 && st.since_log_ms >= st.log_s * 1000 - 500) {
		static const char *const methods[] = { "sdam", "uefi", "coulomb", "ocv", "charger" };

		st.since_log_ms = 0;
		say("battery: native: SOC=%d.%d%% (%s; voltage says %d.%d%%) V=%d mV I=%d mA (discharge +) T=%d.%d C (%s) charger=%s "
		    "ext=%d usb=%d icl=%d mA status=%d battery=%d src=%s (%llu looks, %llu failed)\n", st.shown_tenths / 10,
		    st.shown_tenths % 10, methods[st.method], ppm_o / 10000, ppm_o / 1000 % 10, avg_uv / 1000, avg_ma,
		    st.t_dc / 10, st.t_dc < 0 ? -st.t_dc % 10 : st.t_dc % 10, st.t_src, chg_state_name(charge_state), external,
		    state.usb_type, state.usb_current_ua / 1000, state.status, present,
		    st.reporting && st.mode == 1 ? "native" : st.mode == 2 ? "uefi (look only)" : "uefi", st.looks, st.failures);
	}
	if (st.charger_ok) {
		hakios_chg_hold_window(avg_uv, avg_ua, window_ms, st.shown_tenths, st.t_dc, external);
	}
	return true;
}

/* the PMIC cannot be believed for now: iOS is given the loader's snapshot again, and told so */
static void
give_up(const char *why)
{
	if (!st.reporting) {
		return;
	}
	st.reporting = false;
	native_state = 3;
	say("battery: native: %s: iOS is given xnuloader's snapshot again (%llu failures so far)\n", why, st.failures);
	if (st.mode == 1) {
		hakios_battery_source_lost(HAKIOS_BATTERY_SOURCE_PMIC);
	}
}

static void
native_thread(__unused void *parameter, __unused wait_result_t result)
{
	hakios_thread_prefer_e(HK_E_POLL, "battery pmic");
	uint64_t last = mach_absolute_time();
	long long sum_uv = 0, sum_ua = 0;
	unsigned samples = 0, window_ms = 0;

	for (;;) {
		uint64_t now, ns;
		unsigned dt_ms;
		int uv, ua;

		delay_for_interval(SAMPLE_MS, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - last, &ns);
		last = now;
		dt_ms = (unsigned)(ns / NSEC_PER_MSEC);
		if (dt_ms > SAMPLE_LONGEST_MS) {
			dt_ms = SAMPLE_LONGEST_MS;
		}
		if (!qg_sample(&uv, &ua)) {
			st.failures++;
			st.good = 0;
			if (++st.bad >= BAD_LOOKS) {
				give_up("readings of the gauge failed three times in a row");
			}
			continue;
		}
		st.bad = 0;
		if (st.mode == 1 && !st.reporting && st.fault_looks == 0 && ++st.good >= GOOD_AGAIN) {
			st.reporting = true;
			st.good = 0;
			native_state = st.mode;
			say("battery: native: the gauge reads again: iOS is given its readings again\n");
		}
		{
			const int charging = ua < BAT_GAINING_MA * 1000;
			const int usable = bsoc_usable_mah(bsoc_fcc_mah(st.learned_mah, st.t_dc, charging), st.t_dc);

			bsoc_count(&st.soc, ua, dt_ms, usable);
		}
		st.v30_uv += (int)((long long)(uv - st.v30_uv) * (dt_ms < 30000 ? dt_ms : 30000) / 30000);
		sum_uv += uv;
		sum_ua += ua;
		samples++;
		window_ms += dt_ms;
		if (window_ms >= LOOK_MS - 500) {
			if (look(sum_uv, sum_ua, samples, window_ms)) {
				st.fault_looks = 0;
			} else if (++st.fault_looks >= 2) {
				give_up("the gauge says there is no battery and nothing else agrees");
			}
			sum_uv = sum_ua = 0;
			samples = 0;
			window_ms = 0;
		}
	}
}

/* ---- the start -------------------------------------------------------------------------------------------- */

static bool
type_plausible(const struct blk *b)
{
	return b->type != 0x00 && b->type != 0xff && b->type != QG_TYPE;
}

static void
fall_back(const char *why)
{
	native_state = 3;
	say("battery: native: %s: xnuloader's snapshot (the UEFI's) stays the battery iOS is given\n", why);
}

void
hakios_battery_pmic_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t mode = 1, log_s = 5, nosdam = 0, r_override = 0;
	uint8_t kind[2], status[2];
	struct sdam sd;
	int uv, ua, soc_loader = -1, mv_l = 0, ma_l = 0, c_l = -273, a = -1, b = -1, c, c_pon = -1, from;
	uint32_t rtc_now = 0;
	int age = -1;
	bool have_rtc = false, loader_whole;
	uint16_t id;
	thread_t thread;

	PE_parse_boot_argn("battery_native", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	if (mode > 2) {
		mode = 1;
	}
	PE_parse_boot_argn("battery_native_log", &log_s, sizeof(log_s));
	PE_parse_boot_argn("battery_native_nosdam", &nosdam, sizeof(nosdam));
	PE_parse_boot_argn("battery_native_r_mohm", &r_override, sizeof(r_override));
	native_state = 3;       /* (until it is known to work) */
	if (board == NULL || board->qgauge.peripheral == 0) {
		fall_back("this board's board file names no fuel gauge (qgauge { })");
		return;
	}
	if (!hakios_spmi_map(&arb)) {
		say("battery: native: no PMIC arbiter this driver knows (version %#x)\n", arb.version);
		fall_back("no PMIC arbiter");
		return;
	}
	id = board->qgauge.peripheral;
	if (!blk_find(&qg, id)) {
		say("battery: native: no channel of the arbiter is the fuel gauge (slave %u, registers %#x)\n", id >> 8, (id & 0xff) << 8);
		fall_back("the fuel gauge is not on the arbiter");
		return;
	}
	if (blk_read(&qg, REG_TYPE, kind, 2) != NULL || blk_read(&qg, QG_STATUS1, status, 2) != NULL) {
		fall_back("the fuel gauge does not answer");
		return;
	}
	qg.type = kind[0];
	qg.subtype = kind[1];
	if (kind[0] != QG_TYPE || (kind[1] != 3 && kind[1] != 4)) {
		say("battery: native: the fuel gauge block is of type %#x, subtype %#x (a QGauge is type 0x0d, subtype 3 or 4)\n", kind[0], kind[1]);
		fall_back("not a QGauge");
		return;
	}
	if (!(status[0] & QG_OK_BIT) || !(status[0] & QG_PRESENT_BIT)) {
		say("battery: native: the fuel gauge's status is %#x (QG_OK bit 7, battery present bit 0)\n", status[0]);
		fall_back("the fuel gauge is not ok, or says there is no battery");
		return;
	}
	i_lsb_nua = kind[1] == 3 ? 152588 : 305176;
	qg.ok = true;
	if (!qg_sample(&uv, &ua)) {
		fall_back("the fuel gauge's first reading is not one (a reset word, or a voltage no cell has)");
		return;
	}
	/* the other blocks: what is missing costs a part of what is read, not the whole */
	if (board->qgauge.sdam != 0 && blk_find(&sdam_blk, board->qgauge.sdam)) {
		sdam_blk.ok = true;
	}
	if (board->rtc.peripheral != 0 && blk_find(&rtc_blk, board->rtc.peripheral)) {
		rtc_blk.ok = true;
	}
	if (board->charger.base != 0) {
		for (unsigned n = 0; n < B_COUNT; n++) {
			if (n != B_DCIN && blk_find(&chg[n], (uint16_t)(board->charger.base + n)) && blk_read(&chg[n], REG_TYPE, kind, 2) == NULL) {
				chg[n].type = kind[0];
				chg[n].subtype = kind[1];
				chg[n].ok = type_plausible(&chg[n]);
			}
		}
	}
	st.charger_ok = chg[B_CHGR].ok && chg[B_DCDC].ok && chg[B_USBIN].ok;
	{
		struct chgr probe;

		if (st.charger_ok && (!chgr_read(&probe) || probe.state > 7)) {
			st.charger_ok = false;
		}
	}
	sdam_load(&sd);
	if (nosdam) {
		sd.ok = false;
		sd.why = "battery_native_nosdam=1";
	}
	have_rtc = rtc_count(&rtc_now);
	if (have_rtc && sd.time != 0 && rtc_now >= sd.time) {
		age = (int)(rtc_now - sd.time > 0x7fffffff ? 0x7fffffff : rtc_now - sd.time);
	}
	loader_whole = hakios_battery_loader_snapshot(&soc_loader, &mv_l, &ma_l, &c_l);
	st.mode = mode;
	st.log_s = log_s;
	{
		uint32_t live = 0;

		PE_parse_boot_argn("battery_native_temp", &live, sizeof(live));
		st.temp_forced = live != 0;
	}
	st.learned_mah = sd.ok ? sd.learned_mah : 0;
	st.cycles = sd.ok ? sd.cycles : 0;
	st.r_mohm = r_override != 0 && r_override <= 1000 ? (int)r_override : sd.ok && sd.rbat_mohm >= 20 && sd.rbat_mohm <= 300 ? sd.rbat_mohm : BAT_R_MOHM;
	/* temperature: the snapshot's (taken at this boot), else Android's saved one if it is under six hours old, else 25 C */
	if (loader_whole && plausible_c(c_l)) {
		st.t_dc = c_l * 10;
		st.t_src = "uefi";
	} else if (sd.ok && age >= 0 && age < SDAM_FRESH_S && sd.temp_dc >= -400 && sd.temp_dc <= 1000) {
		st.t_dc = sd.temp_dc;
		st.t_src = "sdam";
	} else {
		st.t_dc = 250;
		st.t_src = "assumed";
	}
	measure_temperature();
	{
		const int charging = ua < BAT_GAINING_MA * 1000, ocv_uv = uv + (int)((long long)ua * st.r_mohm / 1000);
		uint8_t pon[2];

		c = bsoc_ppm_at(ocv_uv, st.t_dc, charging) / 100;
		if (blk_stable(&qg, QG_S7_PON_OCV, pon, 2) == NULL) {
			const uint32_t raw = le(pon, 2);
			const long long pon_uv = (long long)raw * 194637 / 1000;

			if (raw != 0 && raw != 0x8000 && raw != 0xffff && pon_uv >= 3000000 && pon_uv <= 4500000) {
				c_pon = bsoc_ppm_at((int)pon_uv, st.t_dc, 0) / 100;
			}
		}
		a = sd.ok ? (int)sd.soc * 100 : -1;
		b = loader_whole && soc_loader >= 0 ? soc_loader * 100 : -1;
		st.soc.ppm = bsoc_anchor(a, b, c, c_pon, ua, &from) * 100;
		st.method = from == BSOC_FROM_SDAM ? 0 : from == BSOC_FROM_UEFI ? 1 : 3;
		say("battery: native: QGauge %#x/%#x status %#x %#x (slave %u, registers %#x); SDAM %s%s (valid %u soc %u%% temp %d.%d C "
		    "rbat %d mOhm time %u, now %d s old (-1: not known), learned %d mAh, cycles %d); snapshot %s (soc %d%% %d mV %d mA %d C)\n",
		    qg.type, qg.subtype, status[0], status[1], id >> 8, (id & 0xff) << 8, sd.ok ? "ok" : "not used: ",
		    sd.ok ? "" : sd.why, sd.valid, sd.soc, sd.temp_dc / 10, sd.temp_dc < 0 ? -sd.temp_dc % 10 : sd.temp_dc % 10,
		    sd.rbat_mohm, sd.time, age, sd.learned_mah, sd.cycles, loader_whole ? "whole" : "none", soc_loader, mv_l, ma_l, c_l);
		say("battery: native: charger types (type/subtype) CHGR %#x/%#x DCDC %#x/%#x BATIF %#x/%#x USBIN %#x/%#x TYPEC %#x/%#x "
		    "MISC %#x/%#x: %s%s; RTC %s\n", chg[B_CHGR].type, chg[B_CHGR].subtype, chg[B_DCDC].type, chg[B_DCDC].subtype,
		    chg[B_BATIF].type, chg[B_BATIF].subtype, chg[B_USBIN].type, chg[B_USBIN].subtype, chg[B_TYPEC].type,
		    chg[B_TYPEC].subtype, chg[B_MISC].type, chg[B_MISC].subtype, st.charger_ok ? "charger read" :
		    "no charger (the current says whether one is plugged in)", board->charger.base == 0 ? " (no charger { } in the board file)" : "",
		    have_rtc ? "read" : "not read");
		say("battery: native: first reading V=%d mV I=%d mA at %d.%d C (%s), R=%d mOhm; S7 power-on OCV says %d.%02d%% (0: none); "
		    "charge: Android's %d, snapshot's %d, voltage's %d (hundredths of a percent) -> %d.%02d%% from %s\n", uv / 1000, ua / 1000,
		    st.t_dc / 10, st.t_dc < 0 ? -st.t_dc % 10 : st.t_dc % 10, st.t_src, st.r_mohm, c_pon < 0 ? 0 : c_pon / 100, c_pon < 0 ? 0 : c_pon % 100,
		    a, b, c, st.soc.ppm / 10000, st.soc.ppm / 100 % 100, from == BSOC_FROM_SDAM ? "Android's saved figure" :
		    from == BSOC_FROM_UEFI ? "the firmware's snapshot" : "the voltage");
	}
	st.ref_ppm = st.soc.ppm;
	st.v30_uv = uv;
	st.reporting = mode == 1;
	native_method = st.method;
	native_state = (int)mode;
	say("battery: native: %s: samples every %d ms, a look every %d s\n", mode == 1 ?
	    "iOS is given the PMIC's battery, and the snapshot if this stops" : "looking only: iOS keeps the snapshot", SAMPLE_MS,
	    LOOK_MS / 1000);
	if (st.charger_ok) {
		hakios_chg_hold_init();         /* (boot-arg chg_hold: the one writer of the charger, in its own file) */
	}
	if (kernel_thread_start(native_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		fall_back("no thread for it");
	}
}
