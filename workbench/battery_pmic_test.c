/*
 * The battery driver that reads the PMIC (drivers/board/battery_pmic.c), unchanged, run as a host program: the
 * kernel's interfaces are workbench/fakekernel, the registers a model of the SoC's PMIC arbiter (spmi_model.h) with the
 * Mi 9T's blocks behind it -- the fuel gauge (QGauge), the SDAM Android saved its state in, the SMB5 charger's blocks and the
 * PMIC's clock -- on the test phone phone-keys, which has them at places no real phone has (slave 2, so a driver that
 * kept a Mi 9T's address would read nothing). The battery.c side of it (what Darwin is handed) is a stub here that
 * keeps what it is told: workbench/battery_driver_test.c has the real one.
 *
 * What the driver must never do is the first thing looked at: not one write to any block (the model counts them) and not one
 * read of a register that is not on its list (the model tells which register every read began at); and the source text
 * names neither hakios_spmi_write() nor hakios_spmi_map_write().
 *
 * Time: the driver's clock and its waits run battery_pmic_test_speed times faster than a real one, so that minutes of a
 * discharge are a second or two.
 *
 *   battery_pmic_test SCENARIO      one scenario a process: the driver keeps what it read in statics
 */
#include <ctype.h>
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#include "spmi_model.h"

#define SPEED   200u

static uint64_t
driver_clock(void)
{
	return mach_absolute_time() * SPEED;
}

#define N_PERIPHERALS   11
enum { M_QG, M_SDAM, M_CHGR, M_DCDC, M_BATIF, M_USBIN, M_DCIN, M_TYPEC, M_MISC, M_RTC, M_UNUSED };
static struct model {
	struct spmi_peripheral p;       /* (first: the model's hook is handed this) */
	bool seen[256];                 /* the registers a read began at */
} mod[N_PERIPHERALS];

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static int bus_held;
void hakios_spmi_lock(void) { __atomic_fetch_add(&bus_held, 1, __ATOMIC_RELAXED); }
void hakios_spmi_unlock(void) { __atomic_fetch_sub(&bus_held, 1, __ATOMIC_RELAXED); }

/* board/chg_hold.c (the one writer of the charger, tested by chg_hold_test.c): here only counted, and it is never started */
static unsigned chg_hold_windows, chg_hold_inits;
void hakios_chg_hold_window(int avg_uv, int avg_ua, unsigned window_ms, int soc_tenths, int t_dc, bool plugged)
{
	(void)avg_uv; (void)avg_ua; (void)window_ms; (void)soc_tenths; (void)t_dc; (void)plugged;
	chg_hold_windows++;
}
void hakios_chg_hold_init(void) { chg_hold_inits++; }

/* board/pmic_adc.c (tested by pmic_adc_test.c): the temperature it would measure; false: none */
static volatile bool adc_answers;
static volatile int adc_dc = 250;
bool
hakios_pmic_adc_battery(int *dc)
{
	if (adc_answers) {
		*dc = adc_dc;
	}
	return adc_answers;
}

/* what battery.c would be handed */
#define KERNEL 1
#include <sys/board/input.h>
static pthread_mutex_t told_lock = PTHREAD_MUTEX_INITIALIZER;
static struct hakios_battery_state told;
static unsigned reports, lost_calls, told_source, live_reports;

void
hakios_battery_report_source(const struct hakios_battery_state *b, unsigned source, bool temperature_live)
{
	pthread_mutex_lock(&told_lock);
	told = *b;
	told_source = source;
	live_reports += temperature_live;
	reports++;
	pthread_mutex_unlock(&told_lock);
}

void
hakios_battery_source_lost(unsigned source __unused)
{
	pthread_mutex_lock(&told_lock);
	lost_calls++;
	pthread_mutex_unlock(&told_lock);
}

/* the loader's snapshot, as a test wants it */
static bool snap_whole;
static int snap_soc = -1, snap_mv = 4000, snap_ma = 0, snap_c = 35;
bool
hakios_battery_loader_snapshot(int *soc, int *mv, int *ma, int *c)
{
	*soc = snap_soc;
	*mv = snap_mv;
	*ma = snap_ma;
	*c = snap_c;
	return snap_whole;
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define mach_absolute_time driver_clock
#include "board/board.c"
#include "board/battery_pmic.c"
#undef mach_absolute_time

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

static unsigned
reports_now(void)
{
	return __atomic_load_n(&reports, __ATOMIC_RELAXED);
}

static struct hakios_battery_state
last_told(void)
{
	struct hakios_battery_state copy;

	pthread_mutex_lock(&told_lock);
	copy = told;
	pthread_mutex_unlock(&told_lock);
	return copy;
}

/* ---- the model ----------------------------------------------------------------------------------- */

static void
set_bytes(unsigned which, uint8_t reg, uint32_t value, unsigned n)
{
	pthread_mutex_lock(&spmi.lock);
	for (unsigned i = 0; i < n; i++) {
		mod[which].p.reg[(reg + i) & 0xff] = (uint8_t)(value >> (8 * i));
	}
	pthread_mutex_unlock(&spmi.lock);
}

/* what the gauge reads: millivolts, and milliamperes (more than 0 out of the battery) */
static void
qg_set(int mv, int ma)
{
	set_bytes(M_QG, 0xC0, (uint32_t)(((long long)mv * 1000000 + 97318) / 194637), 2);
	set_bytes(M_QG, 0xC6, (uint32_t)(int16_t)((long long)ma * 1000000 / 305176), 2);
}

static void
qg_raw(uint16_t v, int16_t i)
{
	set_bytes(M_QG, 0xC0, v, 2);
	set_bytes(M_QG, 0xC6, (uint16_t)i, 2);
}

static void
sdam_set(int soc, int temp_dc, int rbat, uint32_t time, int learned)
{
	set_bytes(M_SDAM, 0x04, 0x2E, 1);
	set_bytes(M_SDAM, 0x46, 1, 1);
	set_bytes(M_SDAM, 0x47, (uint32_t)soc, 1);
	set_bytes(M_SDAM, 0x48, (uint16_t)temp_dc, 2);
	set_bytes(M_SDAM, 0x4A, (uint32_t)rbat, 2);
	set_bytes(M_SDAM, 0x54, time, 4);
	for (unsigned i = 0; i < 8; i++) {
		set_bytes(M_SDAM, (uint8_t)(0x58 + 2 * i), 800 + 10 * i, 2);       /* the buckets: 804 on average */
	}
	set_bytes(M_SDAM, 0x68, (uint32_t)learned, 2);
	set_bytes(M_SDAM, 0x80, 0x12345678, 4);
}

/* what the charger says: plugged in or not, its state, the input current limit (50 mA a step), the kind of charger */
static void
charger_set(bool plugged, int state, int icl_steps, uint8_t apsd_result, uint8_t qc)
{
	set_bytes(M_CHGR, 0x06, (uint32_t)state, 1);
	set_bytes(M_USBIN, 0x10, plugged ? 0x10 : 0, 1);
	set_bytes(M_USBIN, 0x07, 0x01, 1);
	set_bytes(M_USBIN, 0x08, plugged ? apsd_result : 0, 1);
	set_bytes(M_USBIN, 0x09, plugged ? qc : 0, 1);
	set_bytes(M_DCDC, 0x08, plugged ? (uint32_t)icl_steps : 0, 1);
	set_bytes(M_DCDC, 0x0B, plugged ? 0x11 : 0, 1);
	set_bytes(M_TYPEC, 0x09, plugged ? 0x20 : 0, 1);
	set_bytes(M_TYPEC, 0x0B, plugged ? 0x01 : 0, 1);
}

static void
looked_at(struct spmi_peripheral *p, uint8_t reg)
{
	((struct model *)(void *)p)->seen[reg] = true;
}

/*
 * A phone: the arbiter where its SoC file has it, the gauge, its SDAM, the charger's blocks and the clock where its board
 * says, the whole thing healthy, on battery at 3.9 V and 300 mA, SDAM at 60%.
 */
static void
phone(void)
{
	const struct hakios_board *b;
	const uint16_t charger_ids[] = { 0, 1, 2, 3, 4, 5, 6 };
	static const uint8_t types[7][2] = { { 0x23, 0x01 }, { 0x24, 0x01 }, { 0x12, 0x01 }, { 0x22, 0x01 }, { 0x2a, 0x01 }, { 0x2b, 0x01 }, { 0x2c, 0x01 } };

	board = "phone-keys";
	b = hakios_board();
	if (b == NULL) {
		return;
	}
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	for (unsigned i = 0; i < N_PERIPHERALS; i++) {
		mod[i].p.looked_at = looked_at;
	}
	mod[M_QG].p.id = b->qgauge.peripheral;
	mod[M_SDAM].p.id = b->qgauge.sdam;
	for (unsigned i = 0; i < 7; i++) {
		const unsigned which = i == 0 ? M_CHGR : i == 1 ? M_DCDC : i == 2 ? M_BATIF : i == 3 ? M_USBIN : i == 4 ? M_DCIN :
		    i == 5 ? M_TYPEC : M_MISC;

		mod[which].p.id = (uint16_t)(b->charger.base + charger_ids[i]);
		mod[which].p.reg[0x04] = types[i][0];
		mod[which].p.reg[0x05] = types[i][1];
	}
	mod[M_RTC].p.id = b->rtc.peripheral;
	/* channels of another system's first, as real tables have, then this system's */
	spmi_channel(3, &mod[M_QG].p, 3);
	spmi_channel(4, &mod[M_QG].p, spmi.ee);
	spmi_channel(5, &mod[M_SDAM].p, spmi.ee);
	spmi_channel(6, &mod[M_CHGR].p, spmi.ee);
	spmi_channel(7, &mod[M_DCDC].p, spmi.ee);
	spmi_channel(8, &mod[M_BATIF].p, spmi.ee);
	spmi_channel(9, &mod[M_USBIN].p, spmi.ee);
	spmi_channel(10, &mod[M_DCIN].p, spmi.ee);
	spmi_channel(11, &mod[M_TYPEC].p, spmi.ee);
	spmi_channel(12, &mod[M_MISC].p, spmi.ee);
	spmi_channel(13, &mod[M_RTC].p, spmi.ee);
	mod[M_QG].p.reg[0x04] = 0x0D;
	mod[M_QG].p.reg[0x05] = 0x04;
	mod[M_QG].p.reg[0x08] = 0x81;
	mod[M_QG].p.reg[0x09] = 0x02;
	set_bytes(M_QG, 0x70, 20037, 2);        /* the PMIC's power-on OCV: 3.9 V */
	mod[M_RTC].p.reg[0x05] = 0x01;
	mod[M_RTC].p.reg[0x46] = 0x80;
	set_bytes(M_RTC, 0x48, 1000000, 4);
	qg_set(3900, 300);
	sdam_set(60, 283, 0, 1000000 - 600, 0);
	charger_set(false, 0, 0, 0, 0);
	snap_whole = true;
	snap_soc = 60;
	snap_c = 35;
	fake_delay_divisor = SPEED;
}

/* every read began at a register of the driver's list, and nothing was ever written */
static void
read_only(void)
{
	static const uint8_t qg[] = { 0x04, 0x08, 0x70, 0xC0, 0xC6 }, sdam[] = { 0x04, 0x46, 0x4E, 0x56, 0x5E, 0x66, 0x80 },
	    chgr[] = { 0x04, 0x06 }, dcdc[] = { 0x04, 0x08, 0x0B }, batif[] = { 0x04, 0x10 }, usbin[] = { 0x04, 0x07, 0x10 },
	    typec[] = { 0x04, 0x09 }, misc[] = { 0x04 }, dcin[] = { 0 }, rtc[] = { 0x04, 0x46, 0x48 };
	static const struct { unsigned which; const uint8_t *list; unsigned n; } lists[] = {
		{ M_QG, qg, sizeof(qg) }, { M_SDAM, sdam, sizeof(sdam) }, { M_CHGR, chgr, sizeof(chgr) }, { M_DCDC, dcdc, sizeof(dcdc) },
		{ M_BATIF, batif, sizeof(batif) }, { M_USBIN, usbin, sizeof(usbin) }, { M_TYPEC, typec, sizeof(typec) },
		{ M_MISC, misc, sizeof(misc) }, { M_DCIN, dcin, 0 }, { M_RTC, rtc, sizeof(rtc) },
	};

	CHECK(spmi.writes == 0 && spmi.denied == 0, "the driver wrote to the PMIC (%u writes, %u refused)", spmi.writes, spmi.denied);
	for (unsigned i = 0; i < N_PERIPHERALS; i++) {
		CHECK(mod[i].p.writes == 0, "peripheral %u written %u times", i, mod[i].p.writes);
	}
	CHECK(spmi.elsewhere == 0, "the driver read or wrote where nothing of the arbiter is (%u)", spmi.elsewhere);
	for (unsigned l = 0; l < sizeof(lists) / sizeof(lists[0]); l++) {
		for (unsigned reg = 0; reg < 256; reg++) {
			bool allowed = false;

			for (unsigned k = 0; k < lists[l].n; k++) {
				allowed |= lists[l].list[k] == reg;
			}
			CHECK(!mod[lists[l].which].seen[reg] || allowed, "peripheral %u: a read began at register %#x, which is not on the list", lists[l].which, reg);
		}
	}
}

/* the file names no function that writes (its comments say they are not used) */
static void
source_never_writes(void)
{
	static const char *const files[] = { "battery_pmic.c", "battery_soc_core.h" };
	char path[512];

	for (unsigned f = 0; f < 2; f++) {
		const char *here = __FILE__, *slash = strrchr(here, '/');
		size_t dir = slash ? (size_t)(slash - here) : 0;
		FILE *in;
		char *text;
		long size;
		bool in_comment = false, in_string = false, in_line = false, found = false;

		snprintf(path, sizeof(path), "%.*s/../drivers/board/%s", (int)dir, here, files[f]);
		in = fopen(path, "r");
		CHECK(in != NULL, "%s is read", path);
		if (in == NULL) {
			continue;
		}
		fseek(in, 0, SEEK_END);
		size = ftell(in);
		fseek(in, 0, SEEK_SET);
		text = calloc((size_t)size + 1, 1);
		CHECK(fread(text, 1, (size_t)size, in) == (size_t)size, "read");
		fclose(in);
		for (long i = 0; i < size; i++) {
			if (in_comment) {
				if (text[i] == '*' && text[i + 1] == '/') {
					in_comment = false;
					i++;
				}
				continue;
			}
			if (in_line) {
				in_line = text[i] != '\n';
				continue;
			}
			if (in_string) {
				in_string = text[i] != '"' || text[i - 1] == '\\';
				continue;
			}
			if (text[i] == '/' && text[i + 1] == '*') {
				in_comment = true;
				i++;
				continue;
			}
			if (text[i] == '/' && text[i + 1] == '/') {
				in_line = true;
				continue;
			}
			if (text[i] == '"') {
				in_string = true;
				continue;
			}
			found |= strncmp(text + i, "hakios_spmi_write", 17) == 0 || strncmp(text + i, "hakios_spmi_map_write", 21) == 0 ||
			    (strncmp(text + i, "wr(", 3) == 0 && (i == 0 || (!isalnum((unsigned char)text[i - 1]) && text[i - 1] != '_')));
		}
		CHECK(!found, "%s calls a function that writes", files[f]);
		free(text);
	}
}

static void
started(void)
{
	/* (the driver says what it began with in its first lines) */
	fake_delay_divisor = SPEED;
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* the charge in percent that the voltage gives at those values, for a saved figure that agrees */
static int
agreeing_percent(int mv, int ma, int t_dc)
{
	return (bsoc_ppm_at(mv * 1000 + ma * BAT_R_MOHM, t_dc, ma < -20) + 5000) / 10000;
}

/* on battery: the gauge's figures are handed on, and the count follows the current */
static void
healthy_discharging(void)
{
	struct hakios_battery_state s;
	int start;
	uint64_t t0, elapsed_ms;
	const int soc = agreeing_percent(3900, 300, 350);

	phone();
	sdam_set(soc, 283, 0, 1000000 - 600, 0);
	snap_soc = soc;
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("battery: native: QGauge 0xd/0x4"), "the gauge's type said: %s", log_text);
	CHECK(logged("SDAM ok"), "Android's saved state read: %s", log_text);
	CHECK(logged("from Android's saved figure"), "the start: %s", log_text);
	CHECK(native_state == 1, "state %d", native_state);
	start = st.soc.ppm;
	t0 = driver_clock();
	WAIT_FOR(reports_now() >= 40, 20000);
	elapsed_ms = (driver_clock() - t0) / 1000000;
	s = last_told();
	CHECK(reports_now() >= 40, "reports %u", reports_now());
	CHECK(told_source == HAKIOS_BATTERY_SOURCE_PMIC, "the PMIC's source");
	CHECK(live_reports == 0, "the temperature is not given as live (%u)", live_reports);
	CHECK(s.size == sizeof(s) && s.present == 1 && s.external == 0 && s.status == 2, "present %d external %d status %d", s.present, s.external, s.status);
	CHECK(s.voltage_uv >= 3895000 && s.voltage_uv <= 3905000, "voltage %d", s.voltage_uv);
	CHECK(s.current_ua <= -299000 && s.current_ua >= -301500, "current %d (Darwin's way round: negative while it gives)", s.current_ua);
	CHECK(s.temperature_hundredths == 3500, "the snapshot's 35 C: %d", s.temperature_hundredths);
	CHECK(s.design_uah == 4000000 && s.full_uah == 3989000, "design %d full %d", s.design_uah, s.full_uah);
	CHECK(s.cycles == 835, "cycles %d", s.cycles);
	CHECK(s.usb_type == 0 && s.usb_current_ua == 0 && s.usb_voltage_uv == 0, "no port");
	/* the count: 300 mA for the time that passed, of 3873 mAh, against the start (the voltage pulls it a little) */
	{
		const double usable_uah = 3989.0 * (9900 - 190) / 10000 * 1000, used_uah = 300000.0 * (double)elapsed_ms / 3600000.0;
		const double expect_ppm = used_uah / usable_uah * 1e6;
		const int moved = start - st.soc.ppm;

		CHECK(moved > expect_ppm - 3000 && moved < expect_ppm + 3000, "the count moved %d ppm, expected %.0f (in %llu ms)", moved, expect_ppm,
		    (unsigned long long)elapsed_ms);
	}
	CHECK(s.percent_hundredths <= soc * 100 && s.percent_hundredths >= soc * 100 - 300, "shown %d for a start at %d%%", s.percent_hundredths, soc);
	CHECK(logged("battery: native: SOC="), "a line a look: %s", log_text);
	CHECK(logged("(coulomb;") || logged("(sdam;"), "the method said");
	CHECK(logged("charger=inhibit"), "the charger idle: %s", log_text);
	CHECK(logged("src=native"), "the source said");
	CHECK(lost_calls == 0, "never given up");
	read_only();
}

/* on a charger: charging, the port's kind and limit, the count going up */
static void
healthy_charging(void)
{
	struct hakios_battery_state s;
	const int soc = agreeing_percent(3950, -1500, 350);

	phone();
	snap_soc = soc;
	sdam_set(soc, 283, 0, 1000000 - 600, 0);
	qg_set(3950, -1500);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 12, 20000);
	s = last_told();
	CHECK(reports_now() >= 12, "reports %u", reports_now());
	CHECK(s.external == 1 && s.status == 1, "external %d status %d", s.external, s.status);
	CHECK(s.current_ua >= 1499000 && s.current_ua <= 1501500, "charging: +%d uA", s.current_ua);
	CHECK(s.usb_type == 2 && s.usb_current_ua == 3000000 && s.usb_voltage_uv == 5000000, "a charger: type %d limit %d uA, %d uV", s.usb_type,
	    s.usb_current_ua, s.usb_voltage_uv);
	CHECK(s.percent_hundredths >= soc * 100 && s.percent_hundredths <= soc * 100 + 500, "shown %d for a start at %d%%", s.percent_hundredths, soc);
	CHECK(native_charger == CHG_FULLON, "state %d", native_charger);
	CHECK(logged("charger=fast"), "said: %s", log_text);
	/* a 9 V charger, a computer's port, a charging port */
	charger_set(true, CHG_FULLON, 10, 0x20, 0x02);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 2, 5000);
	}
	s = last_told();
	CHECK(s.usb_type == 2 && s.usb_voltage_uv == 9000000 && s.usb_current_ua == 500000, "QC2 at 9 V: type %d, %d uV, %d uA", s.usb_type,
	    s.usb_voltage_uv, s.usb_current_ua);
	charger_set(true, CHG_FULLON, 10, 0x01, 0x01);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 2, 5000);
	}
	CHECK(last_told().usb_type == 1, "a computer's port: %d", last_told().usb_type);
	charger_set(true, CHG_FULLON, 10, 0x04, 0x01);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 2, 5000);
	}
	CHECK(last_told().usb_type == 3, "a charging port: %d", last_told().usb_type);
	charger_set(true, CHG_FULLON, 10, 0x00, 0x01);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 2, 5000);
	}
	CHECK(last_told().usb_type == 5, "a Type-C cable whose charger is of no kind known: %d", last_told().usb_type);
	read_only();
}

/* unplugged and plugged in again */
static void
unplug_plug(void)
{
	unsigned n;
	const int soc = agreeing_percent(3950, -1500, 350);

	phone();
	snap_soc = soc;
	sdam_set(soc, 283, 0, 1000000 - 600, 0);
	qg_set(3950, -1500);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 4, 20000);
	CHECK(last_told().status == 1 && last_told().external == 1, "charging first");
	charger_set(false, CHG_INHIBIT, 0, 0, 0);
	qg_set(3900, 400);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 3, 20000);
	CHECK(last_told().status == 2 && last_told().external == 0 && last_told().usb_type == 0 && last_told().usb_current_ua == 0,
	    "pulled out: status %d external %d", last_told().status, last_told().external);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	qg_set(3950, -1500);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 3, 20000);
	CHECK(last_told().status == 1 && last_told().external == 1, "plugged in again: status %d external %d", last_told().status, last_told().external);
	/* plugged in, and the current is not into the battery (a phone that draws what the port gives): on a charger, not charging */
	qg_set(3950, 100);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 3, 20000);
	CHECK(last_told().status == 3 && last_told().external == 1, "no current in: status %d", last_told().status);
	/* the charger paused */
	qg_set(3950, -1500);
	charger_set(true, CHG_PAUSE, 60, 0x08, 0x01);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 3, 20000);
	CHECK(last_told().status == 3, "paused: not charging (%d)", last_told().status);
	read_only();
}

/* terminated: full, 100 shown; pulled out, it stays 100 while the count is over 99 */
static void
full_and_held(void)
{
	unsigned n;

	phone();
	snap_soc = 99;
	sdam_set(99, 283, 0, 1000000 - 600, 0);
	qg_set(4390, -80);
	charger_set(true, CHG_TERMINATE, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 10 && last_told().percent_hundredths == 10000, 20000);
	CHECK(last_told().status == 4 && last_told().percent_hundredths == 10000, "full: status %d, %d", last_told().status,
	    last_told().percent_hundredths);
	CHECK(native_method == 4, "the charger said it");
	charger_set(false, CHG_INHIBIT, 0, 0, 0);
	qg_set(4380, 300);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 30, 20000);
	CHECK(last_told().status == 2 && last_told().percent_hundredths == 10000, "pulled out: still 100 (%d, status %d)",
	    last_told().percent_hundredths, last_told().status);
	read_only();
}

/* terminated, the cell neither taking nor giving charge (the charger feeds the phone): 100 is still reached */
static void
full_with_no_current(void)
{
	phone();
	snap_soc = 99;
	sdam_set(99, 283, 0, 1000000 - 600, 0);
	qg_set(4390, 10);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	CHECK(last_told().percent_hundredths == 9900, "99 before the charger says full: %d", last_told().percent_hundredths);
	charger_set(true, CHG_TERMINATE, 60, 0x08, 0x01);
	WAIT_FOR(reports_now() >= 12 && last_told().percent_hundredths == 10000, 20000);
	CHECK(last_told().status == 4 && last_told().percent_hundredths == 10000, "full with no current: status %d, %d",
	    last_told().status, last_told().percent_hundredths);
	read_only();
}

/* 100 is not shown unless the charger says full, whatever the count */
static void
not_full_without_the_charger(void)
{
	phone();
	snap_soc = 100;
	sdam_set(100, 283, 0, 1000000 - 600, 0);
	qg_set(4395, -200);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 12, 20000);
	CHECK(last_told().percent_hundredths <= 9900, "99 at most while it is not full: %d", last_told().percent_hundredths);
	read_only();
}

/* the gauge stops answering: iOS is given the snapshot again; it answers: it is given the gauge's again */
static void
gauge_goes_quiet(void)
{
	unsigned before;

	phone();
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	CHECK(reports_now() >= 3 && lost_calls == 0, "healthy first");
	mod[M_QG].p.silent = true;
	WAIT_FOR(lost_calls >= 1, 20000);
	CHECK(lost_calls == 1, "given up once: %u", lost_calls);
	CHECK(logged("failed three times in a row: iOS is given xnuloader's snapshot again"), "said: %s", log_text);
	CHECK(native_state == 3, "state %d", native_state);
	before = reports_now();
	usleep(100 * 1000);
	CHECK(reports_now() == before, "nothing more is reported while it is quiet");
	mod[M_QG].p.silent = false;
	WAIT_FOR(reports_now() > before, 20000);
	CHECK(reports_now() > before && native_state == 1, "reports again: state %d", native_state);
	CHECK(logged("the gauge reads again"), "said: %s", log_text);
	CHECK(lost_calls == 1, "not given up again");
	read_only();
}

/* a voltage that is a reset word, or one no cell has, is no reading */
static void
nonsense_voltage(void)
{
	phone();
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	qg_raw(0x8000, 100);
	WAIT_FOR(lost_calls >= 1, 20000);
	CHECK(lost_calls == 1, "a reset word: given up (%u)", lost_calls);
	qg_set(3900, 300);
	WAIT_FOR(native_state == 1, 20000);
	CHECK(native_state == 1, "back");
	qg_set(5200, 300);
	WAIT_FOR(lost_calls >= 2, 20000);
	CHECK(lost_calls == 2, "5.2 V: given up (%u)", lost_calls);
	qg_raw(0, 0);
	usleep(50 * 1000);
	CHECK(lost_calls == 2, "zero: still given up");
	read_only();
}

/* a few transfers dropped: some samples are lost, the source is not given up */
static void
a_few_dropped(void)
{
	phone();
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	pthread_mutex_lock(&spmi.lock);
	spmi.drop_reads = 2;
	pthread_mutex_unlock(&spmi.lock);
	WAIT_FOR(st.failures >= 1, 20000);
	WAIT_FOR(reports_now() >= 8, 20000);
	CHECK(st.failures >= 1, "failures counted: %llu", st.failures);
	CHECK(lost_calls == 0 && native_state == 1, "not given up for two: %u", lost_calls);
	CHECK(last_told().voltage_uv >= 3895000 && last_told().voltage_uv <= 3905000, "what was reported is the gauge's: %d", last_told().voltage_uv);
	read_only();
}

/* the gauge is not the gauge, or says it is not ok, or answers with nothing: the loader's snapshot stays */
static void
not_a_qgauge(void)
{
	phone();
	mod[M_QG].p.reg[0x04] = 0x0c;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("is of type 0xc, subtype 0x4"), "said: %s", log_text);
	CHECK(logged("snapshot (the UEFI's) stays"), "said: %s", log_text);
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "state %d, threads %u", native_state, fake_threads_started);
	read_only();
}

static void
gauge_not_ok(void)
{
	phone();
	mod[M_QG].p.reg[0x08] = 0x01;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("not ok, or says there is no battery"), "said: %s", log_text);
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "state %d", native_state);
	read_only();
}

static void
gauge_no_battery(void)
{
	phone();
	mod[M_QG].p.reg[0x08] = 0x80;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "no battery bit: state %d", native_state);
	read_only();
}

static void
nobody_there(void)
{
	phone();
	mod[M_QG].p.silent = true;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("does not answer"), "said: %s", log_text);
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "state %d", native_state);
	read_only();
}

static void
not_on_the_arbiter(void)
{
	phone();
	spmi.map[3] = spmi.map[4] = 0;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("the fuel gauge is not on the arbiter"), "said: %s", log_text);
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "state %d", native_state);
	read_only();
}

static void
first_reading_is_none(void)
{
	phone();
	qg_raw(0x8000, 0);
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("first reading is not one"), "said: %s", log_text);
	CHECK(native_state == 3 && fake_threads_started == 0 && reports_now() == 0, "state %d", native_state);
	read_only();
}

/* a board that names no gauge, and the arbiter's board that is not known */
static void
board_without_a_gauge(void)
{
	board = "phone-cmd";
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(logged("names no fuel gauge"), "said: %s", log_text);
	CHECK(native_state == 3 && spmi.transfers == 0 && reports_now() == 0, "state %d", native_state);
	read_only();
}

static void
unknown_board(void)
{
	board = NULL;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(native_state == 3 && spmi.transfers == 0 && reports_now() == 0, "state %d", native_state);
	CHECK(spmi.writes == 0, "no write");
}

/* on by default (2026-12-12): with no boot-arg the PMIC is read, iOS is told, nothing is written; battery_native=0: nothing at all */
static void
on_by_default(void)
{
	phone();
	boot_args = "";
	hakios_battery_pmic_init();
	CHECK(spmi.transfers > 0 && fake_threads_started == 1, "it runs (%u transfers)", spmi.transfers);
	CHECK(spmi.writes == 0, "no write");
	CHECK(logged("battery: native"), "said");
}

/* battery_native=0: nothing is read and nothing said (the loader's snapshot, as before) */
static void
off_with_zero(void)
{
	phone();
	boot_args = "battery_native=0";
	hakios_battery_pmic_init();
	CHECK(spmi.transfers == 0 && native_state == 0 && reports_now() == 0 && fake_threads_started == 0, "nothing happens (%u transfers)", spmi.transfers);
	CHECK(!logged("battery: native"), "nothing said");
}

/* battery_native=2: the same reads and the same lines, and iOS is given nothing */
static void
look_only(void)
{
	phone();
	boot_args = "battery_native=2 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(native_state == 2, "state %d", native_state);
	WAIT_FOR(st.looks >= 4, 20000);
	CHECK(st.looks >= 4, "looks %llu", st.looks);
	usleep(20 * 1000);
	CHECK(reports_now() == 0 && lost_calls == 0, "nothing given: %u", reports_now());
	CHECK(logged("src=uefi (look only)"), "said: %s", log_text);
	/* even when the gauge goes quiet: the loader's is the source anyway, nothing to give back */
	mod[M_QG].p.silent = true;
	usleep(100 * 1000);
	CHECK(lost_calls == 0, "no hand-back in a look");
	CHECK(!logged("iOS is given"), "and nothing said of handing anything over: %s", log_text);
	read_only();
}

/* Android's saved figure is bad: the magic, the valid flag, a charge over 100; a block that is not an SDAM */
static void
sdam_not_believed(void)
{
	phone();
	set_bytes(M_SDAM, 0x80, 0xdeadbeef, 4);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("SDAM not used: its magic is not Android's"), "said: %s", log_text);
	CHECK(logged("from the firmware's snapshot") || logged("from the voltage"), "started from something else: %s", log_text);
	WAIT_FOR(reports_now() >= 2, 20000);
	CHECK(reports_now() >= 2 && last_told().cycles == 0, "reported, without its cycles: %d", last_told().cycles);
	read_only();
}

static void
sdam_not_valid(void)
{
	phone();
	set_bytes(M_SDAM, 0x46, 0, 1);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("Android did not mark it valid"), "said: %s", log_text);
	read_only();
}

static void
sdam_over_100(void)
{
	phone();
	set_bytes(M_SDAM, 0x47, 101, 1);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("over 100%"), "said: %s", log_text);
	read_only();
}

static void
sdam_wrong_type(void)
{
	phone();
	set_bytes(M_SDAM, 0x04, 0x2f, 1);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("not an SDAM block"), "said: %s", log_text);
	CHECK(native_state == 1, "the rest goes on: %d", native_state);
	read_only();
}

static void
sdam_unreadable(void)
{
	phone();
	mod[M_SDAM].p.silent = true;
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("SDAM not used: "), "said: %s", log_text);
	CHECK(native_state == 1, "the rest goes on: %d", native_state);
	read_only();
}

static void
sdam_ignored_when_told(void)
{
	phone();
	boot_args = "battery_native=1 battery_native_nosdam=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("battery_native_nosdam=1"), "said: %s", log_text);
	read_only();
}

/* the phone ran twice without Android: its saved 90% is not what the voltage says; the snapshot is */
static void
sdam_is_stale(void)
{
	const int soc = agreeing_percent(3750, 200, 350);

	phone();
	qg_set(3750, 200);
	sdam_set(90, 283, 0, 1000000 - 600, 0);
	snap_soc = soc;
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("from the firmware's snapshot"), "said: %s", log_text);
	CHECK(st.soc.ppm >= soc * 10000 - 500 && st.soc.ppm <= soc * 10000 + 500, "starts at the snapshot's %d%%: %d", soc, st.soc.ppm);
	read_only();
}

/* none agree: the voltage's */
static void
nothing_agrees(void)
{
	phone();
	qg_set(3750, 200);
	sdam_set(90, 283, 0, 1000000 - 600, 0);
	snap_soc = 95;
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("from the voltage"), "said: %s", log_text);
	read_only();
}

/* the temperature: the snapshot's, else Android's if it is under six hours old, else 25 C */
static void
temperature_sources(void)
{
	phone();
	snap_whole = false;
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.t_dc == 283 && strcmp(st.t_src, "sdam") == 0, "Android's, 10 minutes old: %d %s", st.t_dc, st.t_src);
	read_only();
}

static void
temperature_sdam_too_old(void)
{
	phone();
	snap_whole = false;
	sdam_set(60, 283, 0, 1000000 - 7 * 3600, 0);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.t_dc == 250 && strcmp(st.t_src, "assumed") == 0, "assumed 25 C: %d %s", st.t_dc, st.t_src);
	read_only();
}

static void
temperature_no_clock(void)
{
	phone();
	snap_whole = false;
	mod[M_RTC].p.silent = true;
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.t_dc == 250, "age not known: Android's temperature is not trusted: %d", st.t_dc);
	CHECK(logged("RTC not read"), "said: %s", log_text);
	CHECK(native_state == 1 && st.soc.ppm > 0, "the rest goes on");
	read_only();
}

static void
temperature_in_the_future(void)
{
	phone();
	snap_whole = false;
	sdam_set(60, 283, 0, 2000000, 0);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.t_dc == 250, "a time after now: no age, 25 C: %d", st.t_dc);
	read_only();
}

/* the snapshot's temperature is the one given to Darwin; as live to the guard only when told */
static void
temperature_live_when_told(void)
{
	phone();
	boot_args = "battery_native=1 battery_native_temp=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	CHECK(live_reports >= 3 && live_reports == reports_now(), "live: %u of %u", live_reports, reports_now());
	read_only();
}

/* the ADC's temperature: given as live, followed; without an answer three times the last one is kept and no longer live */
static void
temperature_measured(void)
{
	unsigned n, l;

	phone();
	adc_answers = true;
	adc_dc = 312;
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.t_dc == 312, "measured at the start: %d", st.t_dc);
	WAIT_FOR(reports_now() >= 3, 20000);
	CHECK(live_reports == reports_now() && last_told().temperature_hundredths == 3120, "live %u of %u, %d", live_reports, reports_now(),
	    last_told().temperature_hundredths);
	adc_dc = -57;
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 2, 20000);
	CHECK(last_told().temperature_hundredths == -570, "followed: %d", last_told().temperature_hundredths);
	adc_answers = false;
	WAIT_FOR(logged("no temperature in 3 looks"), 20000);
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 1, 20000);
	l = live_reports;
	n = reports_now();
	WAIT_FOR(reports_now() >= n + 3, 20000);
	CHECK(live_reports == l && last_told().temperature_hundredths == -570, "still live, or not kept: %u, %d", live_reports - l,
	    last_told().temperature_hundredths);
	adc_answers = true;
	WAIT_FOR(live_reports > l, 20000);
	CHECK(live_reports > l, "measured again, and not live again");
	read_only();
}

/* what Android learnt of the cell's capacity, and its resistance */
static void
learned_capacity_and_resistance(void)
{
	phone();
	sdam_set(60, 283, 120, 1000000 - 600, 3700);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 2, 20000);
	CHECK(last_told().full_uah == 3700000, "the learnt 3700 mAh: %d", last_told().full_uah);
	CHECK(st.r_mohm == 120, "Android's resistance: %d", st.r_mohm);
	read_only();
	/* (a resistance no cell has is the default's, the boot-arg wins over both: next run) */
}

static void
resistance_override(void)
{
	phone();
	sdam_set(60, 283, 9999, 1000000 - 600, 0);
	boot_args = "battery_native=1 battery_native_r_mohm=95";
	started();
	hakios_battery_pmic_init();
	CHECK(st.r_mohm == 95, "the boot-arg's: %d", st.r_mohm);
	read_only();
}

static void
resistance_default(void)
{
	phone();
	sdam_set(60, 283, 9999, 1000000 - 600, 0);
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(st.r_mohm == BAT_R_MOHM, "80: %d", st.r_mohm);
	read_only();
}

/* a charger that cannot be read: the current says if there is one, two looks running */
static void
charger_blocks_silent(void)
{
	phone();
	for (unsigned i = M_CHGR; i <= M_MISC; i++) {
		mod[i].p.silent = true;
	}
	qg_set(3950, -800);
	snap_soc = agreeing_percent(3950, -800, 350);
	sdam_set(snap_soc, 283, 0, 1000000 - 600, 0);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("no charger (the current says whether one is plugged in)"), "said: %s", log_text);
	WAIT_FOR(reports_now() >= 5, 20000);
	CHECK(last_told().external == 1 && last_told().status == 1 && last_told().usb_type == 0, "external %d status %d usb %d",
	    last_told().external, last_told().status, last_told().usb_type);
	qg_set(3900, 400);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 4, 20000);
	}
	CHECK(last_told().external == 0 && last_told().status == 2, "unplugged: external %d status %d", last_told().external, last_told().status);
	read_only();
}

/* the first look has no charger yet: the current alone is not taken for a charger at one look */
static void
charger_blocks_missing_from_the_table(void)
{
	phone();
	spmi.map[6] = spmi.map[7] = spmi.map[8] = spmi.map[9] = spmi.map[10] = spmi.map[11] = spmi.map[12] = 0;
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("no charger (the current says whether one is plugged in)"), "said: %s", log_text);
	WAIT_FOR(reports_now() >= 2, 20000);
	CHECK(reports_now() >= 2 && last_told().external == 0 && last_told().status == 2, "on battery");
	read_only();
}

/* a block that is not what the board file says it is (type 0, or the gauge's own) */
static void
charger_type_unknown(void)
{
	phone();
	mod[M_CHGR].p.reg[0x04] = 0x00;
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("no charger (the current says whether one is plugged in)"), "said: %s", log_text);
	CHECK(logged("CHGR 0/0x1") || logged("CHGR 0x0/0x1"), "its types said: %s", log_text);
	read_only();
}

static void
charger_type_is_the_gauges(void)
{
	phone();
	mod[M_USBIN].p.reg[0x04] = 0x0D;
	boot_args = "battery_native=1";
	started();
	hakios_battery_pmic_init();
	CHECK(logged("no charger (the current says whether one is plugged in)"), "said: %s", log_text);
	read_only();
}

/* a charger that answers at the start and then stops: the current says */
static void
charger_stops_answering(void)
{
	phone();
	qg_set(3950, -800);
	snap_soc = agreeing_percent(3950, -800, 350);
	sdam_set(snap_soc, 283, 0, 1000000 - 600, 0);
	charger_set(true, CHG_FULLON, 60, 0x08, 0x01);
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 3, 20000);
	CHECK(last_told().usb_type == 2, "a charger");
	mod[M_CHGR].p.silent = true;
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 5, 20000);
	}
	CHECK(last_told().external == 1 && last_told().status == 1 && last_told().usb_type == 0, "the current says: external %d status %d",
	    last_told().external, last_told().status);
	CHECK(st.failures > 0 && native_state == 1, "the gauge still gives");
	read_only();
}

/* the gauge says no battery, and the battery interface agrees: reported as missing; if it does not: a fault */
static void
battery_missing(void)
{
	phone();
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 2, 20000);
	set_bytes(M_QG, 0x08, 0x80, 1);
	set_bytes(M_BATIF, 0x10, 0x30, 1);
	{
		unsigned n = reports_now();

		WAIT_FOR(reports_now() >= n + 2 && last_told().present == 0, 20000);
	}
	CHECK(last_told().present == 0, "no battery said");
	set_bytes(M_BATIF, 0x10, 0x00, 1);
	WAIT_FOR(lost_calls >= 1, 20000);
	CHECK(lost_calls == 1, "the gauge alone says so: a fault of the source (%u)", lost_calls);
	set_bytes(M_QG, 0x08, 0x81, 1);
	WAIT_FOR(native_state == 1 && last_told().present == 1, 20000);
	CHECK(native_state == 1 && last_told().present == 1, "back");
	read_only();
}

/* the source reads no register it does not list, and the file is read-only by its own text */
static void
never_writes(void)
{
	source_never_writes();
}

/* an arbiter that never ends a command: nothing is read, nothing hangs */
static void
arbiter_deaf(void)
{
	phone();
	spmi.deaf = true;
	boot_args = "battery_native=1";
	hakios_battery_pmic_init();
	CHECK(native_state == 3 && reports_now() == 0 && fake_threads_started == 0, "state %d", native_state);
	CHECK(spmi.writes == 0, "no writes");
}

/* a gauge of the first subtype (5 A): its current's step is the half */
static void
gauge_5a(void)
{
	phone();
	mod[M_QG].p.reg[0x05] = 0x03;
	set_bytes(M_QG, 0xC6, 1311 * 2, 2);     /* 400 mA at the 5 A step (152.588 uA) */
	boot_args = "battery_native=1 battery_native_log=1";
	started();
	hakios_battery_pmic_init();
	WAIT_FOR(reports_now() >= 2, 20000);
	CHECK(last_told().current_ua <= -399000 && last_told().current_ua >= -401500, "400 mA at the 5 A subtype: %d", last_told().current_ua);
	read_only();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "healthy_discharging", healthy_discharging }, { "healthy_charging", healthy_charging }, { "unplug_plug", unplug_plug },
		{ "full_and_held", full_and_held }, { "full_with_no_current", full_with_no_current }, { "not_full_without_the_charger", not_full_without_the_charger },
		{ "gauge_goes_quiet", gauge_goes_quiet }, { "nonsense_voltage", nonsense_voltage }, { "a_few_dropped", a_few_dropped },
		{ "not_a_qgauge", not_a_qgauge }, { "gauge_not_ok", gauge_not_ok }, { "gauge_no_battery", gauge_no_battery },
		{ "nobody_there", nobody_there }, { "not_on_the_arbiter", not_on_the_arbiter }, { "first_reading_is_none", first_reading_is_none },
		{ "board_without_a_gauge", board_without_a_gauge }, { "unknown_board", unknown_board }, { "on_by_default", on_by_default }, { "off_with_zero", off_with_zero },
		{ "look_only", look_only }, { "sdam_not_believed", sdam_not_believed }, { "sdam_not_valid", sdam_not_valid },
		{ "sdam_over_100", sdam_over_100 }, { "sdam_wrong_type", sdam_wrong_type }, { "sdam_unreadable", sdam_unreadable },
		{ "sdam_ignored_when_told", sdam_ignored_when_told }, { "sdam_is_stale", sdam_is_stale }, { "nothing_agrees", nothing_agrees },
		{ "temperature_sources", temperature_sources }, { "temperature_sdam_too_old", temperature_sdam_too_old },
		{ "temperature_no_clock", temperature_no_clock }, { "temperature_in_the_future", temperature_in_the_future },
		{ "temperature_live_when_told", temperature_live_when_told }, { "temperature_measured", temperature_measured }, { "learned_capacity_and_resistance", learned_capacity_and_resistance },
		{ "resistance_override", resistance_override }, { "resistance_default", resistance_default },
		{ "charger_blocks_silent", charger_blocks_silent }, { "charger_blocks_missing_from_the_table", charger_blocks_missing_from_the_table },
		{ "charger_type_unknown", charger_type_unknown }, { "charger_type_is_the_gauges", charger_type_is_the_gauges },
		{ "charger_stops_answering", charger_stops_answering }, { "battery_missing", battery_missing }, { "never_writes", never_writes },
		{ "arbiter_deaf", arbiter_deaf }, { "gauge_5a", gauge_5a },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
