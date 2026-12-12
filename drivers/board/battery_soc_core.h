/*
 * The charge of a Mi 9T's battery from what the PMIC's fuel gauge (QGauge) lets be read, as arithmetic alone: the
 * host tests it (workbench/battery_soc_test.c) and drivers/board/battery_pmic.c uses it. Integers only.
 *
 * The charge is Android's own scale: a cell at its cutoff voltage (3400 mV) is 0% and one at full is 100%, over
 * the vendor's profile of the cell (battery_profile_davinci.h: open-circuit voltage against charge, by temperature).
 * Where it starts is the figure Android left in the gauge's SDAM, if the voltage agrees with it, else what the voltage
 * says; from there the current's integral moves it (coulomb counting: the phone is never at rest, so the cell's
 * voltage alone gives the charge only where the voltage curve is steep) and the voltage pulls it back, slowly, where
 * the curve is steep enough to be believed.
 *
 * Units: V in microvolts, I in microamperes (more than 0 while the battery GIVES charge: the gauge's own sign, the
 * opposite of struct hakios_battery_state's), temperatures in tenths of a degree, the charge in parts per million
 * of the usable range (bsoc.ppm; 10000 are 1%), and in hundredths of a percent where a table says it.
 */
#ifndef HAKIOS_BATTERY_SOC_CORE_H
#define HAKIOS_BATTERY_SOC_CORE_H

#include <stdint.h>
#include "battery_profile_davinci.h"

#define BSOC_FULL_PPM           1000000
#define BSOC_CUTOFF_UV          3400000         /* qcom,vbatt-cutoff-mv: 0% */
#define BSOC_FULL_UV            4400000         /* qcom,max-voltage-uv */
#define BSOC_FULL_RAW_MAX       9900            /* Android never takes full for more than 99% of the table's */
#define BSOC_AGREE              1500            /* hundredths of a percent: the same 15 points as battery_core.h's BAT_AGREE_TENTHS */
#define BSOC_SNAP_MS            300000          /* a gap that wide for this long: the voltage's figure is taken */
#define BSOC_TAU_MS             1800000         /* the voltage pulls the count in this time (before its weight) */
#define BSOC_MAX_PPM_PER_MS_DIV 60              /* ... and by no more than 1% in 10 minutes: 10000 ppm / 600000 ms = 1 ppm / 60 ms */

/* The charge at OCV_DMV (0.1 mV) in one column of a table of ROWS: hundredths of a percent, clamped to the table's ends. */
static inline int
bsoc_column(const uint16_t *data, unsigned columns, unsigned column, int ocv_dmv)
{
	if (ocv_dmv >= (int)data[column]) {
		return batp_pc[0];
	}
	if (ocv_dmv <= (int)data[(BATP_ROWS - 1) * columns + column]) {
		return batp_pc[BATP_ROWS - 1];
	}
	for (unsigned i = 0; i + 1 < BATP_ROWS; i++) {
		const int hi = data[i * columns + column], lo = data[(i + 1) * columns + column];

		if (hi >= ocv_dmv && ocv_dmv >= lo) {
			if (hi == lo) {
				return batp_pc[i];
			}
			return batp_pc[i] + ((int)batp_pc[i + 1] - (int)batp_pc[i]) * (hi - ocv_dmv) / (hi - lo);
		}
	}
	return batp_pc[BATP_ROWS - 1];
}

/* ... and between the two columns that bracket the temperature (the temperature held to the table's ends) */
static inline int
bsoc_lookup_in(const uint16_t *data, unsigned columns, const int8_t *temps, int ocv_uv, int t_dc)
{
	const int ocv = ocv_uv / 100;
	unsigned j = 0;

	if (t_dc < temps[0] * 10) {
		t_dc = temps[0] * 10;
	}
	if (t_dc > temps[columns - 1] * 10) {
		t_dc = temps[columns - 1] * 10;
	}
	while (j + 1 < columns && t_dc > temps[j] * 10) {
		j++;
	}
	if (t_dc == temps[j] * 10 || j == 0) {
		return bsoc_column(data, columns, j, ocv);
	}
	{
		const int a = bsoc_column(data, columns, j - 1, ocv), b = bsoc_column(data, columns, j, ocv);

		return a + (b - a) * (t_dc - temps[j - 1] * 10) / ((temps[j] - temps[j - 1]) * 10);
	}
}

/* the charge, hundredths of a percent of the whole table (qg_interpolate_soc), CHARGING: the table of a cell that takes charge */
static inline int
bsoc_raw(int ocv_uv, int t_dc, int charging)
{
	return charging ? bsoc_lookup_in(&batp_v1[0][0], 5, batp_t1, ocv_uv, t_dc) :
	       bsoc_lookup_in(&batp_v2[0][0], 6, batp_t2, ocv_uv, t_dc);
}

/* where Android's scale has 0% and 100% at that temperature, in the table's hundredths of a percent */
static inline int
bsoc_cutoff_raw(int t_dc)
{
	return bsoc_lookup_in(&batp_v2[0][0], 6, batp_t2, BSOC_CUTOFF_UV, t_dc);
}

static inline int
bsoc_full_raw(int t_dc)
{
	const int full = bsoc_lookup_in(&batp_v1[0][0], 5, batp_t1, BSOC_FULL_UV, t_dc);

	return full < BSOC_FULL_RAW_MAX ? full : BSOC_FULL_RAW_MAX;
}

/* a raw figure on Android's scale, ppm of the range from the cutoff to full, held to 0 .. 1000000 */
static inline int
bsoc_scale_ppm(int raw, int t_dc)
{
	const int cut = bsoc_cutoff_raw(t_dc), full = bsoc_full_raw(t_dc);
	long long ppm;

	if (full <= cut) {
		return 0;
	}
	ppm = (long long)(raw - cut) * BSOC_FULL_PPM / (full - cut);
	return ppm < 0 ? 0 : ppm > BSOC_FULL_PPM ? BSOC_FULL_PPM : (int)ppm;
}

/* the charge for a cell whose open-circuit voltage is OCV_UV, on Android's scale, ppm */
static inline int
bsoc_ppm_at(int ocv_uv, int t_dc, int charging)
{
	return bsoc_scale_ppm(bsoc_raw(ocv_uv, t_dc, charging), t_dc);
}

/*
 * Android's own figure for an OCV at power-on (qpnp-qg.c: whole percents of the table, scaled and rounded up): the
 * check that the tables and this arithmetic are Android's, against the numbers in its log
 * ("calcualte_soc=78 pon_soc=77").
 */
static inline int
bsoc_android_percent(int ocv_uv, int t_dc, int *raw_pct, int *cutoff_pct, int *full_pct)
{
	const int raw = (bsoc_raw(ocv_uv, t_dc, 0) + 50) / 100, cut = (bsoc_cutoff_raw(t_dc) + 50) / 100;
	const int full = (bsoc_full_raw(t_dc) + 50) / 100;
	int scaled;

	if (raw_pct) {
		*raw_pct = raw;
	}
	if (cutoff_pct) {
		*cutoff_pct = cut;
	}
	if (full_pct) {
		*full_pct = full;
	}
	if (full <= cut) {
		return 0;
	}
	scaled = ((raw - cut) * 100 + (full - cut) - 1) / (full - cut);
	return scaled < 0 ? 0 : scaled > 100 ? 100 : scaled;
}

/*
 * How steep the curve is where the open-circuit voltage is: the weight, in thousandths, that a voltage's word of the
 * charge is given. A voltage that moves 2 mV for a percent of charge or less says nothing (a measuring error of the
 * current's resistance drop is more than a percent there); 8 mV a percent or more is believed whole.
 */
static inline int
bsoc_weight(int ocv_uv, int t_dc, int charging)
{
	const int span = bsoc_raw(ocv_uv + 5000, t_dc, charging) - bsoc_raw(ocv_uv - 5000, t_dc, charging);
	int slope_dmv;  /* 0.1 mV for 1% of charge */

	if (span <= 0) {
		return 1000;    /* (past the table's end, where the charge does not move: it is 0% or 100%, and so said) */
	}
	slope_dmv = 100 * 100 / span;   /* the 10 mV of the span, in 0.1 mV, for 1% = 100 hundredths */
	return slope_dmv <= 20 ? 0 : slope_dmv >= 80 ? 1000 : (slope_dmv - 20) * 1000 / 60;
}

/* a table of (temperature, value) pairs, the value taken linearly between and held at the ends */
static inline int
bsoc_interp(const int8_t *temps, const uint16_t *values, unsigned n, int t_dc)
{
	unsigned j = 1;

	if (t_dc <= temps[0] * 10) {
		return values[0];
	}
	if (t_dc >= temps[n - 1] * 10) {
		return values[n - 1];
	}
	while (j < n - 1 && t_dc > temps[j] * 10) {
		j++;
	}
	return (int)values[j - 1] + ((int)values[j] - (int)values[j - 1]) * (t_dc - temps[j - 1] * 10) / ((temps[j] - temps[j - 1]) * 10);
}

/* the cell's full charge, mAh, at that temperature: what the gauge learnt (LEARNED_MAH, 2500 to 4400) or the profile's */
static inline int
bsoc_fcc_mah(int learned_mah, int t_dc, int charging)
{
	if (learned_mah >= 2500 && learned_mah <= 4400) {
		return learned_mah;
	}
	return charging ? bsoc_interp(batp_f1_t, batp_f1, 5, t_dc) : bsoc_interp(batp_f2_t, batp_f2, 6, t_dc);
}

/* the charge from the cutoff to full, mAh: what 1000000 ppm are */
static inline int
bsoc_usable_mah(int fcc_mah, int t_dc)
{
	return (int)((long long)fcc_mah * (bsoc_full_raw(t_dc) - bsoc_cutoff_raw(t_dc)) / 10000);
}

/* ---- the running count ------------------------------------------------------------------------------- */

struct bsoc {
	int ppm;                        /* the charge now */
	long long residual;             /* uA * ms the count has taken and not yet turned into ppm */
	unsigned gap_ms;                /* how long the voltage has said something 15 points off */
};

/*
 * The current's integral: I_UA (more than 0 out of the battery) for DT_MS, of a battery whose range from cutoff to
 * full is USABLE_MAH. 1 ppm is USABLE_MAH * 3600 uA*ms (1 mAh is 3.6e9 uA*ms, 1e6 ppm of it).
 */
static inline void
bsoc_count(struct bsoc *s, int i_ua, unsigned dt_ms, int usable_mah)
{
	const long long unit = (long long)(usable_mah > 0 ? usable_mah : 1) * 3600;
	long long total = s->residual + (long long)i_ua * dt_ms, d;

	d = total / unit;
	s->residual = total - d * unit;
	d = (long long)s->ppm - d;
	if (d < 0) {
		d = 0;
		s->residual = 0;
	} else if (d > BSOC_FULL_PPM) {
		d = BSOC_FULL_PPM;
		s->residual = 0;
	}
	s->ppm = (int)d;
}

/*
 * The voltage's pull: the count moves toward OCV_PPM (what the open-circuit voltage says) by WEIGHT/1000 of the gap
 * in BSOC_TAU_MS, but never more than 1% in ten minutes; a gap of 15 points or more that lasts BSOC_SNAP_MS is taken
 * at once (the count was wrong, or the figure it started from: 1 then, else 0). To be called only when the voltage can be believed (a
 * load that is not heavy, a voltage inside the cell's range).
 */
static inline int
bsoc_pull(struct bsoc *s, int ocv_ppm, int weight, unsigned dt_ms)
{
	const long long gap = (long long)ocv_ppm - s->ppm;
	long long step, most;

	if (gap >= BSOC_AGREE * 100 || -gap >= BSOC_AGREE * 100) {
		s->gap_ms += dt_ms;
		if (s->gap_ms >= BSOC_SNAP_MS) {
			s->ppm = ocv_ppm;
			s->residual = 0;
			s->gap_ms = 0;
			return 1;
		}
	} else {
		s->gap_ms = 0;
	}
	step = gap * weight / 1000 * dt_ms / BSOC_TAU_MS;
	most = dt_ms / BSOC_MAX_PPM_PER_MS_DIV;
	if (step > most) {
		step = most;
	} else if (step < -most) {
		step = -most;
	}
	s->ppm += (int)step;
	return 0;
}

/*
 * Where the count starts. A: the figure Android left in the gauge's SDAM (hundredths of a percent; < 0 none), B: the
 * firmware's snapshot (< 0 none), C: the voltage's under the load of the first look, C_PON: the voltage's at the last
 * power-on, at rest (< 0 none). I_UA: the load of the first look. The answer is the figure, and BSOC_FROM_* says whose.
 * Android's own is taken if it agrees with either of the voltage's (within 15 points), else the firmware's if it agrees
 * with the voltage's, else the voltage's; a load over 3 A makes the voltage's no judge, and then it is Android's, or the
 * firmware's, and the voltage's only when there is neither.
 */
enum { BSOC_FROM_VOLTAGE = 0, BSOC_FROM_SDAM = 1, BSOC_FROM_UEFI = 2 };

static inline int
bsoc_agree(int a, int b)
{
	return a - b <= BSOC_AGREE && b - a <= BSOC_AGREE;
}

static inline int
bsoc_anchor(int a, int b, int c, int c_pon, int i_ua, int *from)
{
	if (i_ua > 3000000 || i_ua < -3000000) {
		*from = a >= 0 ? BSOC_FROM_SDAM : b >= 0 ? BSOC_FROM_UEFI : BSOC_FROM_VOLTAGE;
		return a >= 0 ? a : b >= 0 ? b : c;
	}
	if (a >= 0 && (bsoc_agree(a, c) || (c_pon >= 0 && bsoc_agree(a, c_pon)))) {
		*from = BSOC_FROM_SDAM;
		return a;
	}
	if (b >= 0 && bsoc_agree(b, c)) {
		*from = BSOC_FROM_UEFI;
		return b;
	}
	*from = BSOC_FROM_VOLTAGE;
	return c;
}

/*
 * What may be shown (tenths of a percent) of an estimate: Android's limits. Never 100 unless the charger says full
 * (99 until then), and once shown 100 it stays so while the count is not under 99%; never under 1% while the
 * voltage (averaged over about 30 s) is above the cutoff by 5 mV, and 0 only under that.
 */
static inline int
bsoc_limit_tenths(int estimate, int shown, int vavg_mv, int full)
{
	if (full) {
		return 1000;
	}
	if (shown >= 1000 && estimate >= 990) {
		return 1000;
	}
	if (estimate > 990) {
		estimate = 990;
	}
	if (vavg_mv >= BSOC_CUTOFF_UV / 1000 + 5 && estimate < 10) {
		estimate = 10;
	}
	return estimate < 0 ? 0 : estimate;
}

/* Android's SOC_MONOTONIC register (msoc * 255 / 100) and its inverse, the percent it came from */
static inline int
bsoc_msoc_to_reg(int msoc)
{
	return msoc * 255 / 100;
}

static inline int
bsoc_reg_to_msoc(int reg)
{
	return (reg * 100 + 254) / 255;
}

/* ---- the charger ------------------------------------------------------------------------------------- */

/* SMB5's BATTERY_CHARGER_STATUS_1 [2:0] */
enum { CHG_INHIBIT, CHG_TRICKLE, CHG_PRE, CHG_FULLON, CHG_TAPER, CHG_TERMINATE, CHG_PAUSE, CHG_DISABLE };

/* the charger says the cell is full: terminated, or inhibited after it at 99% or more, or the taper's end (under qg-iterm-ma at the cell's top) */
static inline int
bsoc_charger_full(int state, int soc_tenths, int i_ua, int v_uv)
{
	if (state == CHG_TERMINATE) {
		return 1;
	}
	if (state == CHG_INHIBIT && soc_tenths >= 990) {
		return 1;
	}
	return state == CHG_TAPER && i_ua < 0 && -i_ua < 350000 && v_uv >= 4380000;
}

/* Linux's POWER_SUPPLY_STATUS_* as BoardBattery.cpp reads them: 1 charging, 2 discharging, 3 not charging, 4 full */
static inline int
bsoc_status(int external, int state, int gaining, int full)
{
	if (!external) {
		return 2;
	}
	if (full) {
		return 4;
	}
	/* (STATE < 0: the charger is not read, and the current's word is all there is) */
	if ((state < 0 || (state >= CHG_TRICKLE && state <= CHG_TAPER)) && gaining) {
		return 1;
	}
	return 3;
}

#endif /* HAKIOS_BATTERY_SOC_CORE_H */
