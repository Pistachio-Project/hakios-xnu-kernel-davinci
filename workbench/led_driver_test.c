/*
 * The notification light's driver (drivers/board/led.c) against the model of the PMIC arbiter (spmi_model.h) with a
 * tri-LED module, three LPGs and their look-up table behind it. What it must never do: touch the red LED's LPG, give a
 * duty above the tree's breathing pattern (13 %), light on a lit display, or leave a light on at the run's end.
 *
 *   led_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"
#include "spmi_model.h"

extern char log_text[];

/* tri-LED, the three LPGs (red, green, blue), the table */
enum { M_TRILED, M_RED, M_GREEN, M_BLUE, M_LUT, MODELS };
static struct spmi_peripheral model[MODELS];
static unsigned highest;        /* the highest duty value given, of 512 */
static bool stuck;              /* the tri-LED module does not take what is written */
static bool others;             /* the channels are another system's to write */
static bool blind;              /* the look-up table does not read as written */

static void
written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	if (!(stuck && p == &model[M_TRILED]) && !(blind && p == &model[M_LUT] && reg < 0xc8)) {
		p->reg[reg] = value;
	}
	if (p == &model[M_LUT] && reg >= 0x42 && reg < 0xc0 && !(reg & 1) && value > highest) {
		highest = value;
	}
	if (p != &model[M_LUT] && reg == 0x44 && value > highest) {
		highest = value;
	}
}

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define get led_get
#include "board/board.c"
#include "board/led.c"
#undef get

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond) do { for (int waited = 0; !(cond) && waited < 3000; waited += 5) usleep(5000); } while (0)

static void
phone(const char *name, const char *arguments)
{
	static const uint8_t ids[MODELS] = { 0xd0, 0xb1, 0xb2, 0xb3, 0xb0 };
	const struct hakios_board *b;

	board = name;
	boot_args = arguments;
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	for (int i = 0; i < MODELS; i++) {
		model[i].id = (uint16_t)((b->torch.flash & 0xf00) | ids[i]);
		model[i].written = written;
		spmi_channel(10 + (uint32_t)i, &model[i], others ? spmi.ee + 1 : spmi.ee);
	}
	model[M_TRILED].reg[0x04] = 0x19;
	model[M_TRILED].reg[0x46] = 0x01;       /* a bit that is not ours, to be left as it was */
	model[M_GREEN].reg[0x05] = model[M_BLUE].reg[0x05] = 0x11;
	hakios_led_init();
}

static uint8_t
reg(int which, uint8_t r)
{
	return spmi_get(&model[which], r);
}

static bool
dark_leds(void)
{
	return reg(M_TRILED, 0x46) == 0x01 && !(reg(M_GREEN, 0x46) & 0x80) && !(reg(M_BLUE, 0x46) & 0x80);
}

static bool
breathing(void)
{
	return reg(M_TRILED, 0x46) == 0x61 && reg(M_GREEN, 0x46) == 0x82 && reg(M_BLUE, 0x46) == 0x82 && reg(M_LUT, 0xc8) == 0x06;
}

static void
never(void)
{
	CHECK(model[M_RED].writes == 0, "%u writes to the red LED's LPG", model[M_RED].writes);
	CHECK(highest <= 66, "a duty of %u of 512, above 13 %%", highest);
	CHECK(spmi.elsewhere == 0, "%u accesses where nothing of the arbiter is", spmi.elsewhere);
}

static void
notify(uint32_t value)
{
	CHECK(fake_dev_write("hakios-led", &value, sizeof(value)) == 0, "/dev/hakios-led takes a number");
}

static void
turned_off(void)
{
	phone("phone-keys", "led=0");
	usleep(100 * 1000);
	hakios_led_screen(true);
	hakios_led_quiesce();
	CHECK(spmi.transfers == 0 && log_text[0] == 0, "led=0: not a read, not a word");
}

static void
board_without_the_part(void)
{
	phone("phone-cmd", "led=3");
	usleep(100 * 1000);
	CHECK(logged("lists no \"led-pm6150l\"") && spmi.transfers == 0, "said, and nothing read: %s", log_text);
}

static void
look_only(void)
{
	phone("phone-keys", "led=1");
	WAIT_FOR(logged("led: done"));
	CHECK(logged("type 0x19") && spmi.writes == 0, "a look writes nothing: %s", log_text);
}

static void
self_test(void)
{
	phone("phone-keys", "led=2");
	WAIT_FOR(logged("led: done"));
	CHECK(logged("green (\"left\") ON") && logged("blue (\"right\") ON"), "both lit in turn: %s", log_text);
	CHECK(highest == 51, "at 10 %% (%u of 512)", highest);
	CHECK(dark_leds(), "and both out again");
	never();
}

static void
only_on_a_dark_display(void)
{
	phone("phone-keys", "led=3");
	WAIT_FOR(logged("/dev/hakios-led:"));
	notify(1);
	usleep(100 * 1000);
	CHECK(spmi.writes == 0, "lit display: nothing written (%u)", spmi.writes);
	hakios_led_screen(true);
	WAIT_FOR(breathing());
	CHECK(breathing(), "dark: both breathe: %s", log_text);
	CHECK(reg(M_GREEN, 0x41) == 0x13 && reg(M_GREEN, 0x42) == 0x43 && reg(M_GREEN, 0x40) == 0x1b && reg(M_GREEN, 0x56) == 26,
	    "1 ms period, the tree's ramp");
	hakios_led_screen(false);
	WAIT_FOR(dark_leds());
	CHECK(dark_leds(), "lit: out");
	hakios_led_screen(true);
	WAIT_FOR(breathing());
	CHECK(breathing(), "dark again, still unread: they breathe again");
	notify(0);
	WAIT_FOR(dark_leds());
	CHECK(dark_leds(), "read: out");
	notify(1);
	WAIT_FOR(breathing());
	hakios_led_quiesce();
	CHECK(dark_leds(), "the run's end puts them out");
	never();
}

static void
write_does_not_stick(void)
{
	stuck = true;
	phone("phone-keys", "led=3");
	WAIT_FOR(logged("/dev/hakios-led:"));
	hakios_led_screen(true);
	notify(1);
	WAIT_FOR(logged("given up on"));
	CHECK(logged("given up on") && dark_leds(), "given up, everything off: %s", log_text);
	never();
}

static void
table_reads_otherwise(void)
{
	blind = true;
	phone("phone-keys", "led=3");
	WAIT_FOR(logged("/dev/hakios-led:"));
	notify(1);
	hakios_led_screen(true);
	WAIT_FOR(breathing());
	CHECK(breathing() && !logged("given up on"), "the table is not read back: %s", log_text);
	never();
}

/* the reads before the switch-off's write all fail: the switches are written all the same */
static void
off_without_a_read(void)
{
	phone("phone-keys", "led=3");
	WAIT_FOR(logged("/dev/hakios-led:"));
	notify(1);
	hakios_led_screen(true);
	WAIT_FOR(logged("led: breathing"));
	spmi.drop_reads = 3;
	hakios_led_quiesce();
	CHECK(reg(M_TRILED, 0x46) == 0, "both switches off: %#x", reg(M_TRILED, 0x46));
	never();
}

static void
not_ours_to_write(void)
{
	others = true;
	phone("phone-keys", "led=2");
	WAIT_FOR(logged("led: done"));
	CHECK(logged("not ours to write through: nothing written") && spmi.writes == 0, "no write: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "turned_off", turned_off }, { "board_without_the_part", board_without_the_part }, { "look_only", look_only },
		{ "self_test", self_test }, { "only_on_a_dark_display", only_on_a_dark_display },
		{ "write_does_not_stick", write_does_not_stick }, { "not_ours_to_write", not_ours_to_write },
		{ "table_reads_otherwise", table_reads_otherwise }, { "off_without_a_read", off_without_a_read },
	};
	const unsigned count = sizeof(scenarios) / sizeof(scenarios[0]);

	for (unsigned i = 0; i < count; i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
