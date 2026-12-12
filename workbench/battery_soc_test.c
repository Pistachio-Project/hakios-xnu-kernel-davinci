/*
 * The arithmetic of the PMIC battery driver (drivers/board/battery_soc_core.h and the profile it reads,
 * battery_profile_davinci.h), as a host program: workbench/run.sh builds it against the kernel's own headers.
 * The profile is the Mi 9T's (Xiaomi F10 Sunwoda, 4000 mAh); what it must give is Android's own, taken from the
 * phone's log: at power-on the gauge's open-circuit voltage of 4114236 uV at 28.3 C gave a table figure of 77%, a
 * cutoff of 2%, a full of 99%, and 78% shown (android-dmesg.txt: "calcualte_soc=78 pon_soc=77").
 *
 *   battery_soc_test SCENARIO      one scenario a process
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board/battery_soc_core.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the table is what a cell is: more charge, more voltage, down the rows and across the temperatures */
static void
profile_is_sane(void)
{
	for (unsigned col = 0; col < 5; col++) {
		for (unsigned i = 1; i < BATP_ROWS; i++) {
			CHECK(batp_v1[i][col] <= batp_v1[i - 1][col], "v1 row %u col %u: %u after %u", i, col, batp_v1[i][col], batp_v1[i - 1][col]);
		}
	}
	for (unsigned col = 0; col < 6; col++) {
		for (unsigned i = 1; i < BATP_ROWS; i++) {
			CHECK(batp_v2[i][col] <= batp_v2[i - 1][col], "v2 row %u col %u: %u after %u", i, col, batp_v2[i][col], batp_v2[i - 1][col]);
		}
	}
	CHECK(batp_pc[0] == 10000 && batp_pc[BATP_ROWS - 1] == 0, "rows run from 100.00%% to 0");
	CHECK(batp_v2[0][3] > 43000 && batp_v2[0][3] < 44500, "full is 4.3 to 4.45 V: %u", batp_v2[0][3]);
	CHECK(batp_v2[BATP_ROWS - 1][3] > 26000 && batp_v2[BATP_ROWS - 1][3] < 30000, "empty is 2.6 to 3 V: %u", batp_v2[BATP_ROWS - 1][3]);
	CHECK(BATP_DESIGN_MAH == 4000, "4000 mAh");
}

/* Android's boot log: 4114236 uV at 28.3 C: table 77, cutoff 2, full 99, shown 78 */
static void
android_power_on(void)
{
	int raw, cut, full, scaled = bsoc_android_percent(4114236, 283, &raw, &cut, &full);

	CHECK(raw == 77 && cut == 2 && full == 99 && scaled == 78, "raw %d cutoff %d full %d scaled %d", raw, cut, full, scaled);
}

/* what the same tables give at 25.0 C (computed apart, by the same lookup in a script that reproduces Android's log) */
static void
vectors_at_25(void)
{
	static const struct { int uv; int tenths; } v[] = {
		{ 4380000, 1000 }, { 4300000, 945 }, { 4200000, 856 }, { 4114236, 777 }, { 4000000, 661 }, { 3900000, 554 },
		{ 3800000, 370 }, { 3700000, 121 }, { 3600000, 26 }, { 3500000, 10 }, { 3400000, 0 },
	};

	for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		const int tenths = bsoc_ppm_at(v[i].uv, 250, 0) / 1000;

		CHECK(tenths >= v[i].tenths - 4 && tenths <= v[i].tenths + 4, "%d uV: %d.%d%%, expected %d.%d%%", v[i].uv, tenths / 10, tenths % 10,
		    v[i].tenths / 10, v[i].tenths % 10);
	}
	CHECK(bsoc_ppm_at(5000000, 250, 0) == BSOC_FULL_PPM && bsoc_ppm_at(2000000, 250, 0) == 0, "past the ends: full and empty");
}

/* where the scale's ends are, by temperature (0.01% of the table) */
static void
ends_by_temperature(void)
{
	static const struct { int t_dc, cut; } e[] = { { 0, 168 }, { 100, 179 }, { 250, 182 }, { 400, 197 }, { 500, 207 } };

	for (unsigned i = 0; i < sizeof(e) / sizeof(e[0]); i++) {
		const int cut = bsoc_cutoff_raw(e[i].t_dc);

		CHECK(cut >= e[i].cut - 3 && cut <= e[i].cut + 3, "cutoff at %d dC: %d, expected %d", e[i].t_dc, cut, e[i].cut);
		CHECK(bsoc_full_raw(e[i].t_dc) == 9900, "full is capped at 99%% of the table at %d dC", e[i].t_dc);
	}
	/* the temperature is held to the table's ends (v2: -10 .. 50 C), and between columns it is linear */
	CHECK(bsoc_ppm_at(3900000, -500, 0) == bsoc_ppm_at(3900000, -100, 0), "colder than the table is the table's coldest");
	CHECK(bsoc_ppm_at(3900000, 900, 0) == bsoc_ppm_at(3900000, 500, 0), "hotter than the table is the table's hottest");
	{
		const int lo = bsoc_ppm_at(3900000, 100, 0), hi = bsoc_ppm_at(3900000, 250, 0), mid = bsoc_ppm_at(3900000, 175, 0);

		CHECK(mid >= (lo < hi ? lo : hi) - 100 && mid <= (lo < hi ? hi : lo) + 100, "between the two columns: %d %d %d", lo, mid, hi);
	}
	CHECK(bsoc_ppm_at(4100000, 250, 1) != bsoc_ppm_at(4100000, 250, 0), "the table of a cell taking charge is another");
	CHECK(bsoc_ppm_at(4200000, 250, 1) < bsoc_ppm_at(4200000, 250, 0), "a cell taking charge reads lower at the same open-circuit voltage? v1 is higher in voltage");
}

/* the voltage is believed where the curve is steep, not on the plateau */
static void
weight_by_slope(void)
{
	const int plateau = bsoc_weight(3800000, 250, 0), top = bsoc_weight(4300000, 250, 0), bottom = bsoc_weight(3550000, 250, 0);

	CHECK(plateau <= 400, "the plateau (3.8 V) is not believed: %d", plateau);
	CHECK(top >= 800, "the top (4.3 V) is: %d", top);
	CHECK(bottom >= 600, "the bottom (3.55 V) is: %d", bottom);
	CHECK(bsoc_weight(4500000, 250, 0) == 1000 && bsoc_weight(3000000, 250, 0) == 1000, "past the ends it does not move: 0 or 100");
}

/* the current's integral */
static void
counting(void)
{
	/* 4000 mAh class: 3986 at 25 C, the usable range 3986 * (9900 - 182) / 10000 */
	const int usable = bsoc_usable_mah(bsoc_fcc_mah(0, 250, 0), 250);
	struct bsoc a = { .ppm = 800000 }, b = { .ppm = 800000 }, c = { .ppm = 100000 };

	CHECK(usable > 3860 && usable < 3890, "usable %d mAh", usable);
	/* 600 mA for an hour is 600 mAh of 3873: 15.49% */
	bsoc_count(&a, 600000, 3600 * 1000, usable);
	CHECK(a.ppm > 800000 - 155500 && a.ppm < 800000 - 154000, "an hour at 600 mA: %d", a.ppm);
	/* the same in a second a step: nothing is lost to the rounding of a step */
	for (int i = 0; i < 3600; i++) {
		bsoc_count(&b, 600000, 1000, usable);
	}
	CHECK(b.ppm - a.ppm >= -1 && b.ppm - a.ppm <= 1, "a second at a time: %d against %d", b.ppm, a.ppm);
	/* and the other way when it charges */
	for (int i = 0; i < 3600; i++) {
		bsoc_count(&b, -600000, 1000, usable);
	}
	CHECK(b.ppm >= 800000 - 2 && b.ppm <= 800000 + 2, "an hour out and an hour in: %d", b.ppm);
	/* never below 0 or over 1000000 */
	bsoc_count(&c, 3000000, 3600 * 1000, usable);
	CHECK(c.ppm == 0 && c.residual == 0, "empty: %d", c.ppm);
	bsoc_count(&c, -3000000, 3 * 3600 * 1000, usable);
	CHECK(c.ppm == BSOC_FULL_PPM, "full: %d", c.ppm);
	/* the capacity the gauge learnt is taken when it is a capacity; 0 or what no cell has is not */
	CHECK(bsoc_fcc_mah(3900, 250, 0) == 3900 && bsoc_fcc_mah(0, 250, 0) == 3986 && bsoc_fcc_mah(100, 250, 0) == 3986 &&
	    bsoc_fcc_mah(9000, 250, 0) == 3986, "learned capacity");
	CHECK(bsoc_fcc_mah(0, 250, 1) == 3987 && bsoc_fcc_mah(0, 0, 1) == 3830 && bsoc_fcc_mah(0, -200, 0) == 3964,
	    "the profile's, charging and not: %d %d %d", bsoc_fcc_mah(0, 250, 1), bsoc_fcc_mah(0, 0, 1), bsoc_fcc_mah(0, -200, 0));
}

/* the voltage's pull */
static void
pulling(void)
{
	struct bsoc s = { .ppm = 500000 };
	unsigned t;
	int snapped = 0;

	/* a little gap, a weak weight: it moves a little */
	for (t = 0; t < 120; t++) {
		snapped |= bsoc_pull(&s, 520000, 200, 5000);
	}
	CHECK(!snapped && s.ppm > 500000 && s.ppm < 520000, "ten minutes: %d", s.ppm);
	/* never more than 1% in ten minutes, however large the weight (a gap of 10 points) */
	s.ppm = 500000;
	for (t = 0; t < 120; t++) {
		snapped |= bsoc_pull(&s, 600000, 1000, 5000);
	}
	CHECK(!snapped && s.ppm - 500000 <= 10000 + 120 && s.ppm - 500000 >= 9000, "ten minutes at most 1%%: %d", s.ppm - 500000);
	/* a gap of 15 points that lasts five minutes: taken at once */
	s.ppm = 500000;
	snapped = 0;
	for (t = 0; t < 59; t++) {
		snapped |= bsoc_pull(&s, 700000, 300, 5000);
	}
	CHECK(!snapped && s.ppm < 520000, "not yet at 295 s: %d", s.ppm);
	snapped = bsoc_pull(&s, 700000, 300, 5000);
	CHECK(snapped && s.ppm == 700000, "at 300 s: %d", s.ppm);
	/* a gap that closes again starts the time anew */
	s.ppm = 500000;
	s.gap_ms = 0;
	for (t = 0; t < 40; t++) {
		(void)bsoc_pull(&s, 700000, 300, 5000);
	}
	(void)bsoc_pull(&s, s.ppm + 1000, 300, 5000);
	CHECK(s.gap_ms == 0, "an agreeing look clears the gap: %u", s.gap_ms);
}

/* where the count starts */
static void
anchors(void)
{
	int from;

	/* Android's agrees with the voltage's */
	CHECK(bsoc_anchor(7800, 9800, 7900, 7700, 300000, &from) == 7800 && from == BSOC_FROM_SDAM, "Android's");
	/* Android's is far from the voltage's under load, near the one at the last power-on */
	CHECK(bsoc_anchor(7800, 9800, 5000, 7600, 300000, &from) == 7800 && from == BSOC_FROM_SDAM, "Android's, by the power-on's");
	/* Android's is stale (the phone ran twice without it): the snapshot's agrees */
	CHECK(bsoc_anchor(7800, 4000, 3900, 3800, 100000, &from) == 4000 && from == BSOC_FROM_UEFI, "the snapshot's");
	/* neither agrees */
	CHECK(bsoc_anchor(7800, 9800, 4000, 3800, 100000, &from) == 4000 && from == BSOC_FROM_VOLTAGE, "the voltage's");
	/* none at all */
	CHECK(bsoc_anchor(-1, -1, 6100, -1, 0, &from) == 6100 && from == BSOC_FROM_VOLTAGE, "the voltage's, alone");
	/* a load over 3 A: the voltage is no judge: Android's, else the snapshot's */
	CHECK(bsoc_anchor(7800, 9800, 2000, 7700, 3500000, &from) == 7800 && from == BSOC_FROM_SDAM, "heavy load: Android's");
	CHECK(bsoc_anchor(-1, 9800, 2000, 7700, 3500000, &from) == 9800 && from == BSOC_FROM_UEFI, "heavy load: the snapshot's");
	CHECK(bsoc_anchor(-1, -1, 2000, -1, -3500000, &from) == 2000 && from == BSOC_FROM_VOLTAGE, "heavy load, nothing else: the voltage's");
	/* 15 points is still the same, 16 not */
	CHECK(bsoc_anchor(5000, -1, 6500, -1, 0, &from) == 5000 && from == BSOC_FROM_SDAM, "15 points agree");
	CHECK(bsoc_anchor(5000, -1, 6501, -1, 0, &from) == 6501 && from == BSOC_FROM_VOLTAGE, "16 points do not");
}

/* what may be shown */
static void
limits(void)
{
	CHECK(bsoc_limit_tenths(1000, 990, 4300, 0) == 990, "100 is not shown till the charger says full");
	CHECK(bsoc_limit_tenths(500, 990, 4300, 1) == 1000, "full: 100");
	CHECK(bsoc_limit_tenths(995, 1000, 4300, 0) == 1000, "once 100 it stays while the count is 99.0 or more");
	CHECK(bsoc_limit_tenths(989, 1000, 4300, 0) == 989, "and goes when under");
	CHECK(bsoc_limit_tenths(1000, 500, 4300, 0) == 990, "99 at most, from below");
	CHECK(bsoc_limit_tenths(3, 20, 3600, 0) == 10, "not under 1%% while the voltage is over the cutoff by 5 mV");
	CHECK(bsoc_limit_tenths(3, 20, 3404, 0) == 3, "0 may be shown under that");
	CHECK(bsoc_limit_tenths(-5, 20, 3300, 0) == 0, "never under 0");
}

/* Android's SOC_MONOTONIC register against its percent: back to the percent it came from */
static void
msoc_register(void)
{
	for (int m = 0; m <= 100; m++) {
		CHECK(bsoc_reg_to_msoc(bsoc_msoc_to_reg(m)) == m, "msoc %d -> %d -> %d", m, bsoc_msoc_to_reg(m), bsoc_reg_to_msoc(bsoc_msoc_to_reg(m)));
	}
}

/* the charger's word */
static void
charger_words(void)
{
	CHECK(bsoc_charger_full(CHG_TERMINATE, 500, 0, 4000000), "terminate is full");
	CHECK(bsoc_charger_full(CHG_INHIBIT, 990, 0, 4000000) && !bsoc_charger_full(CHG_INHIBIT, 500, 0, 4000000),
	    "inhibit is full only at 99%%");
	CHECK(bsoc_charger_full(CHG_TAPER, 990, -300000, 4390000), "the taper's end");
	CHECK(!bsoc_charger_full(CHG_TAPER, 990, -400000, 4390000) && !bsoc_charger_full(CHG_TAPER, 990, -300000, 4300000) &&
	    !bsoc_charger_full(CHG_TAPER, 990, 100000, 4390000), "the taper's middle, or not charging");
	CHECK(!bsoc_charger_full(CHG_FULLON, 990, -100000, 4400000), "fast charging is not full");
	CHECK(bsoc_status(0, CHG_FULLON, 0, 0) == 2, "no charger: discharging");
	CHECK(bsoc_status(1, CHG_FULLON, 1, 0) == 1 && bsoc_status(1, CHG_TAPER, 1, 0) == 1, "charging");
	CHECK(bsoc_status(1, CHG_FULLON, 0, 0) == 3, "a charger and no current in: not charging");
	CHECK(bsoc_status(1, CHG_PAUSE, 1, 0) == 3 && bsoc_status(1, CHG_DISABLE, 1, 0) == 3, "paused or disabled: not charging");
	CHECK(bsoc_status(1, CHG_TERMINATE, 0, 1) == 4, "full");
	CHECK(bsoc_status(1, -1, 1, 0) == 1 && bsoc_status(1, -1, 0, 0) == 3, "a charger that is not read: the current says");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "profile_is_sane", profile_is_sane }, { "android_power_on", android_power_on }, { "vectors_at_25", vectors_at_25 },
		{ "ends_by_temperature", ends_by_temperature }, { "weight_by_slope", weight_by_slope }, { "counting", counting },
		{ "pulling", pulling }, { "anchors", anchors }, { "limits", limits }, { "msoc_register", msoc_register },
		{ "charger_words", charger_words },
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
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
