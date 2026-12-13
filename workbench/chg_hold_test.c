/*
 * The charger hold and the power meter (drivers/board/chg_hold.c), unchanged, run as a host program: the kernel's interfaces are
 * workbench/fakekernel, the registers a model of the PMIC arbiter (spmi_model.h) with the Mi 9T's SMB5 USBIN and DCDC blocks
 * behind it (on the test phone phone-keys, at addresses no real phone has). The model's USBIN answers the write of
 * USBIN_CMD_IL as the hardware does: DCDC's power path then says "USBIN suspended".
 *
 * The test drives the driver the way battery_pmic.c does: a call a window (hakios_chg_hold_window()), with the gauge's averages.
 * What is looked at: the one register written and nothing else; the hold given back at every limit (low charge, low voltage, hot
 * battery, hot phone, the cable pulled), and at the run's end; the sign check; the screen-on and screen-off averages; the
 * modes that must not write; a channel that is not ours; a bit that does not stay.
 *
 *   chg_hold_test SCENARIO      one scenario a process
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#include "spmi_model.h"

enum { M_DCDC, M_USBIN, N_PERIPHERALS };
static struct spmi_peripheral mod[N_PERIPHERALS];
static bool bit_sticks = true;

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static unsigned lock_depth;
void hakios_spmi_lock(void) { lock_depth++; }
void hakios_spmi_unlock(void) { lock_depth--; }
bool hakios_spmi_trylock(void) { lock_depth++; return true; }

/* what the screen and the thermal driver say, as the test wants */
static uint32_t screen_power = 1, screen_changes;
static int32_t hottest = 400;
uint32_t hakios_backlight_power(uint32_t *changes) { *changes = screen_changes; return screen_power; }
int32_t hakios_thermal_hottest(void) { return hottest; }

/* the hardware: a write of USBIN_CMD_IL moves the suspend flag of the power path */
static void
usbin_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	if (reg == 0x40 && !bit_sticks) {
		return;
	}
	p->reg[reg] = value;
	if (reg == 0x40) {
		mod[M_DCDC].reg[0x0B] = (uint8_t)((value & 1) ? (mod[M_DCDC].reg[0x0B] | 0x40) : (mod[M_DCDC].reg[0x0B] & ~0x40));
	}
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/chg_hold.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void
phone(bool ours)
{
	const struct hakios_board *b;

	board = "phone-keys";
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	mod[M_DCDC].id = (uint16_t)(b->charger.base + 1);
	mod[M_USBIN].id = (uint16_t)(b->charger.base + 3);
	mod[M_USBIN].written = usbin_written;
	mod[M_DCDC].reg[0x04] = 0x24;
	mod[M_USBIN].reg[0x04] = 0x22;
	mod[M_USBIN].reg[0x10] = 0x10;          /* plugged in */
	spmi_channel(7, &mod[M_DCDC], spmi.ee);
	spmi_channel(9, &mod[M_USBIN], ours ? spmi.ee : spmi.ee + 1);
	hottest = 400;
	screen_power = 1;
	screen_changes = 0;
	bit_sticks = true;
}

static void
start(const char *args)
{
	boot_args = args;
	hakios_chg_hold_init();
}

static bool
suspended(void)
{
	return (spmi_get(&mod[M_USBIN], 0x40) & 1) != 0;
}

/* one window: 4000 mV, `ma` (the gauge's way: positive is discharge), 5 s */
static void
window(int ma, int soc_tenths, int t_dc, bool plugged)
{
	hakios_chg_hold_window(4000000, ma * 1000, 5000, soc_tenths, t_dc, plugged);
}

static void
held_and_released(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	CHECK(h.ready && h.mode == 1, "ready: %d mode %u", h.ready, h.mode);
	window(-500, 800, 300, true);           /* the first window: the hold is taken (charging at 500 mA before) */
	CHECK(suspended() && h.held, "the USB input suspended");
	CHECK((spmi_get(&mod[M_DCDC], 0x0B) & 0x40) != 0, "and the power path says so");
	CHECK(logged("SUSPENDED"), "said");
	window(350, 799, 300, true);            /* settling: not in the averages */
	window(350, 799, 300, true);            /* the sign check */
	CHECK(logged("positive is discharge"), "sign confirmed: %s", log_text);
	CHECK(logged("power: I=350 mA (battery supplies all), V=4000 mV, P=1400 mW, screen on"), "the power line");
	CHECK(mod[M_USBIN].writes == 1, "one write so far: %u", mod[M_USBIN].writes);
	hakios_chg_hold_quiesce();
	CHECK(!suspended() && !h.held, "given back at the run's end");
	CHECK(logged("charger reads suspend bit 0, power path suspended 0 (charging again)"), "read back said");
	CHECK(mod[M_USBIN].writes == 2 && mod[M_DCDC].writes == 0, "only USBIN_CMD_IL written: %u %u", mod[M_USBIN].writes, mod[M_DCDC].writes);
	CHECK(spmi.denied == 0 && spmi.elsewhere == 0, "%u refused, %u elsewhere", spmi.denied, spmi.elsewhere);
	CHECK(lock_depth == 0, "the bus lock balanced: %u", lock_depth);
}

static void
limits(void)
{
	static const struct { int soc, t_dc, mv; int32_t hot; bool plugged; const char *why; } cases[] = {
		{ 140, 300, 4000, 400, true, "the battery is low" },
		{ 800, 300, 3400, 400, true, "the battery's voltage is low" },
		{ 800, 460, 4000, 400, true, "the battery is hot" },
		{ 800, 300, 4000, 660, true, "the phone is hot (thermal.c)" },
		{ 800, 300, 4000, 400, false, "the cable was pulled" },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		phone(true);
		mod[M_USBIN].reg[0x40] = 0;
		mod[M_DCDC].reg[0x0B] = 0;
		memset(&h, 0, sizeof(h));
		h.sign = 1;
		start("chg_hold=1 chg_hold_delay_s=0");
		window(300, 800, 300, true);
		CHECK(suspended(), "case %u: held", i);
		hottest = cases[i].hot;
		hakios_chg_hold_window(cases[i].mv * 1000, 300000, 5000, cases[i].soc, cases[i].t_dc, cases[i].plugged);
		CHECK(!suspended() && h.done, "case %u (%s): given back", i, cases[i].why);
		CHECK(logged(cases[i].why), "case %u: said why: %s", i, log_text);
		window(300, 800, 300, true);
		CHECK(!suspended(), "case %u: not taken again in the same run", i);
	}
}

static void
averages(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(1000, 800, 300, true);           /* taken */
	window(1000, 800, 300, true);           /* settling */
	window(1000, 800, 300, true);
	window(1000, 800, 300, true);           /* screen on: 4000 mW, 3 windows counted (the first, with the hold taken, is not) */
	screen_power = 0;
	screen_changes++;
	window(150, 800, 300, true);            /* the change: left out, and the settle window after it */
	window(150, 800, 300, true);
	window(100, 800, 300, true);            /* screen off: 400 mW */
	window(100, 800, 300, true);
	CHECK(h.windows[1] == 3 && h.windows[0] == 2, "windows on %u off %u", h.windows[1], h.windows[0]);
	hakios_chg_hold_quiesce();
	CHECK(logged("screen on 4000 mW (3 windows, 15 s), screen off 400 mW (2 windows, 10 s)"), "summary: %s", log_text);
	CHECK(logged("screen off"), "the lines say the screen state");
}

static void
sign_turned(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(-300, 800, 300, true);
	window(-300, 800, 300, true);
	window(-300, 800, 300, true);           /* held and settled, yet the gauge reads negative: its sign is the other way round */
	CHECK(logged("SIGN CHECK") && h.sign == -1, "sign turned: %d", h.sign);
	CHECK(logged("P=1200 mW"), "the power line has the sign turned: %s", log_text);
}

static void
look_only(void)
{
	phone(true);
	start("chg_hold=2 chg_hold_delay_s=0");
	window(-500, 800, 300, true);
	window(-500, 800, 300, true);
	CHECK(!suspended() && mod[M_USBIN].writes == 0, "nothing written");
	CHECK(logged("USB input NOT held (chg_hold=2)"), "the line says the current is not the system's: %s", log_text);
}

static void
off_by_default(void)
{
	phone(true);
	start("");
	window(300, 800, 300, true);
	CHECK(spmi.transfers == 0 && !h.ready && log_text[0] == 0, "nothing happens (%u transfers)", spmi.transfers);
}

static void
not_ours(void)
{
	phone(false);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(300, 800, 300, true);
	CHECK(!h.ready && h.mode == 0 && spmi.writes == 0, "refused, no write");
	CHECK(logged("not ours to write through"), "said");
}

static void
bit_does_not_stay(void)
{
	phone(true);
	bit_sticks = false;
	start("chg_hold=1 chg_hold_delay_s=0");
	window(300, 800, 300, true);
	CHECK(!h.held && h.done && logged("did not stay"), "given up: %s", log_text);
}

static void
already_suspended(void)
{
	phone(true);
	mod[M_USBIN].reg[0x40] = 1;
	mod[M_DCDC].reg[0x0B] = 0x40;
	start("chg_hold=2 chg_hold_delay_s=0");
	CHECK(!suspended() && mod[M_USBIN].writes == 1 && logged("was SUSPENDED when this run began"), "cleared at the start, even looking only: %s", log_text);
}

/* a write that does not take is retried at every window, the guards go on, and the run's end tries several times */
static void
release_retried(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(300, 800, 300, true);
	CHECK(h.held, "held");
	bit_sticks = false;
	window(300, 140, 300, true);            /* low: release fails */
	CHECK(h.held && h.releasing != NULL && logged("NOT given back"), "still held, marked: %s", log_text);
	window(300, 800, 300, true);
	CHECK(h.held, "still held, retried");
	bit_sticks = true;
	window(300, 800, 300, true);
	CHECK(!h.held && !suspended() && h.done, "given back at the next window");
}

static void
quiesce_retries(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(300, 800, 300, true);
	bit_sticks = false;
	hakios_chg_hold_quiesce();
	CHECK(h.held && mod[M_USBIN].writes >= 6, "tried several times: %u writes", mod[M_USBIN].writes);
}

static void
battery_not_fit(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=0");
	window(300, 180, 300, true);            /* 18%: not taken below min + 5 */
	CHECK(!suspended() && h.done && logged("not taken"), "not taken: %s", log_text);
}

static void
delay_waited(void)
{
	phone(true);
	start("chg_hold=1 chg_hold_delay_s=3600");
	window(300, 800, 300, true);
	CHECK(!suspended(), "not before the delay");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "held_and_released", held_and_released }, { "limits", limits }, { "averages", averages }, { "sign_turned", sign_turned },
		{ "look_only", look_only }, { "off_by_default", off_by_default }, { "not_ours", not_ours }, { "bit_does_not_stay", bit_does_not_stay },
		{ "already_suspended", already_suspended }, { "release_retried", release_retried }, { "quiesce_retries", quiesce_retries }, { "battery_not_fit", battery_not_fit }, { "delay_waited", delay_waited },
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
			printf("%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			if (failures) {
				fputs(log_text, stdout);
			}
			return failures != 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
