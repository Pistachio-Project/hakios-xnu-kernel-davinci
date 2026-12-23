/*
 * The flashlight (drivers/board/torch.c) with the battery it takes its guard from, all three real: the battery's driver
 * (battery.c, reading the loader's page of its cache), the PMIC's fuel gauge (battery_pmic.c, on a model of its blocks
 * on the arbiter the flash module is on too) and the flashlight itself. What the guard must do: a light that is lit
 * goes out when the battery is too hot or its source goes quiet for a minute, and when the PMIC's gauge gives no live
 * temperature (its default) the light stays dark, with nothing written to the flash module. Found on the phone: a level
 * is taken by the first write after the guard has said no, and iOS is then shown a light that nothing lights.
 *
 * The battery's and the gauge's clock runs SPEED times faster than the host's, so that 60 s of silence take a fraction
 * of a second; the flashlight's own clock is the host's.
 *
 *   torch_battery_test SCENARIO     one scenario a process: the drivers keep their state in statics
 */
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#include "spmi_model.h"

#define SPEED           200u
#define PAGE            0x4000ul
#define CACHE_PA        0x9f6c0140ull           /* the loader's page: not at its start, as the phone's is not */

/* ---- the drivers themselves: the battery's clock is the phone's, the flashlight's the host's ---------------------- */

static uint64_t
driver_clock(void)
{
	return mach_absolute_time() * SPEED;
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define mach_absolute_time driver_clock
#include "board/board.c"
#include "board/battery.c"
#include "board/battery_pmic.c"
#undef mach_absolute_time
/* (names the flashlight and the gauge both have, which are one each in the phone's kernel: the flashlight's are renamed) */
#define say torch_say
#define give_up torch_give_up
#define get torch_get
#define alarm torch_alarm
#include "board/torch.c"
#undef say
#undef give_up
#undef get
#undef alarm
#undef printf                           /* (battery.c's is the log's: what main prints is the test's) */

/* ---- the phone's blocks: the arbiter, the flash module, and the gauge's and charger's (battery_pmic_test.c's phone) ---- */

static _Alignas(16) uint8_t loader_page[PAGE];
static unsigned loader_mapped;

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	if (phys == (CACHE_PA & ~(PAGE - 1))) {
		loader_mapped++;
		return (vm_offset_t)loader_page;
	}
	return phys;
}

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }

static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }

/* board/chg_hold.c and the loader's log, which this test does not run */
void hakios_chg_hold_window(int avg_uv, int avg_ua, unsigned window_ms, int soc_tenths, int t_dc, bool plugged) { (void)avg_uv; (void)avg_ua; (void)window_ms; (void)soc_tenths; (void)t_dc; (void)plugged; }
void hakios_chg_hold_init(void) { }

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
void hakios_tl(const char *format __unused, ...) { }
void HakiosBatteryReport(const void *state __unused, unsigned size __unused) { }

enum { PERIPHERAL_FLASH, PERIPHERAL_QG, PERIPHERAL_SDAM, PERIPHERAL_CHGR, PERIPHERAL_DCDC, PERIPHERAL_BATIF, PERIPHERAL_USBIN,
    PERIPHERAL_DCIN, PERIPHERAL_TYPEC, PERIPHERAL_MISC, PERIPHERAL_RTC, PERIPHERALS };
static struct spmi_peripheral mod[PERIPHERALS];

#define REG_MODULE_EN   0x46
#define REG_EN_LED      0x4e
#define REG_ITARGET0    0x42
#define REG_IRES        0x49

/* the light is lit when its enable and its channel's are both on (the module's register map, as torch_driver_test.c has it) */
static bool
module_lit(void)
{
	return (mod[PERIPHERAL_FLASH].reg[REG_MODULE_EN] & 0x80) && (mod[PERIPHERAL_FLASH].reg[REG_EN_LED] & 0x01);
}

static void
set_bytes(unsigned which, uint8_t reg, uint32_t value, unsigned n)
{
	pthread_mutex_lock(&spmi.lock);
	for (unsigned i = 0; i < n; i++) {
		mod[which].reg[(reg + i) & 0xff] = (uint8_t)(value >> (8 * i));
	}
	pthread_mutex_unlock(&spmi.lock);
}

/* what the gauge reads: millivolts, and milliamperes out of the battery */
static void
qg_set(int mv, int ma)
{
	set_bytes(PERIPHERAL_QG, 0xC0, (uint32_t)(((long long)mv * 1000000 + 97318) / 194637), 2);
	set_bytes(PERIPHERAL_QG, 0xC6, (uint32_t)(int16_t)((long long)ma * 1000000 / 305176), 2);
}

static int gauge_temp_dc = 283;        /* the SDAM's saved temperature, tenths of a degree (28.3 C) */

static void
sdam_set(int soc, int temp_dc)
{
	set_bytes(PERIPHERAL_SDAM, 0x04, 0x2E, 1);
	set_bytes(PERIPHERAL_SDAM, 0x46, 1, 1);
	set_bytes(PERIPHERAL_SDAM, 0x47, (uint32_t)soc, 1);
	set_bytes(PERIPHERAL_SDAM, 0x48, (uint16_t)temp_dc, 2);
	set_bytes(PERIPHERAL_SDAM, 0x4A, 0, 2);
	set_bytes(PERIPHERAL_SDAM, 0x54, 1000000 - 600, 4);
	for (unsigned i = 0; i < 8; i++) {
		set_bytes(PERIPHERAL_SDAM, (uint8_t)(0x58 + 2 * i), 800 + 10 * i, 2);
	}
	set_bytes(PERIPHERAL_SDAM, 0x80, 0x12345678, 4);
}

static void
phone(void)
{
	static struct hakios_board copy;
	const struct hakios_board *b;
	const uint16_t charger_ids[] = { 0, 1, 2, 3, 4, 5, 6 };
	static const uint8_t types[7][2] = { { 0x23, 0x01 }, { 0x24, 0x01 }, { 0x12, 0x01 }, { 0x22, 0x01 }, { 0x2a, 0x01 }, { 0x2b, 0x01 }, { 0x2c, 0x01 } };
	const unsigned which[7] = { PERIPHERAL_CHGR, PERIPHERAL_DCDC, PERIPHERAL_BATIF, PERIPHERAL_USBIN, PERIPHERAL_DCIN, PERIPHERAL_TYPEC,
	    PERIPHERAL_MISC };

	board = "phone-keys";
	b = hakios_board();
	if (b == NULL) {
		return;
	}
	/* phone-keys has the flash module, the gauge and the charger; the battery's own feature is added to it here */
	copy = *b;
	copy.features |= HAKIOS_HAS_BATTERY_UEFI;
	found = &copy;
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	mod[PERIPHERAL_FLASH].id = b->torch.flash;
	mod[PERIPHERAL_QG].id = b->qgauge.peripheral;
	mod[PERIPHERAL_SDAM].id = b->qgauge.sdam;
	for (unsigned i = 0; i < 7; i++) {
		mod[which[i]].id = (uint16_t)(b->charger.base + charger_ids[i]);
		mod[which[i]].reg[0x04] = types[i][0];
		mod[which[i]].reg[0x05] = types[i][1];
	}
	mod[PERIPHERAL_RTC].id = b->rtc.peripheral;
	spmi_channel(3, &mod[PERIPHERAL_QG], 3);                /* another system's, first, as the tables have */
	spmi_channel(4, &mod[PERIPHERAL_QG], spmi.ee);
	spmi_channel(5, &mod[PERIPHERAL_SDAM], spmi.ee);
	spmi_channel(6, &mod[PERIPHERAL_CHGR], spmi.ee);
	spmi_channel(7, &mod[PERIPHERAL_DCDC], spmi.ee);
	spmi_channel(8, &mod[PERIPHERAL_BATIF], spmi.ee);
	spmi_channel(9, &mod[PERIPHERAL_USBIN], spmi.ee);
	spmi_channel(10, &mod[PERIPHERAL_DCIN], spmi.ee);
	spmi_channel(11, &mod[PERIPHERAL_TYPEC], spmi.ee);
	spmi_channel(12, &mod[PERIPHERAL_MISC], spmi.ee);
	spmi_channel(13, &mod[PERIPHERAL_RTC], spmi.ee);
	spmi_channel(20, &mod[PERIPHERAL_FLASH], spmi.ee);
	mod[PERIPHERAL_FLASH].reg[0x04] = 0x18;
	mod[PERIPHERAL_FLASH].reg[0x05] = 0x07;
	mod[PERIPHERAL_QG].reg[0x04] = 0x0D;
	mod[PERIPHERAL_QG].reg[0x05] = 0x04;
	mod[PERIPHERAL_QG].reg[0x08] = 0x81;
	mod[PERIPHERAL_QG].reg[0x09] = 0x02;
	set_bytes(PERIPHERAL_QG, 0x70, 20037, 2);               /* the power-on open-circuit voltage: 3.9 V */
	mod[PERIPHERAL_RTC].reg[0x05] = 0x01;
	mod[PERIPHERAL_RTC].reg[0x46] = 0x80;
	set_bytes(PERIPHERAL_RTC, 0x48, 1000000, 4);
	qg_set(3900, 300);
	sdam_set(60, gauge_temp_dc);
	fake_delay_divisor = SPEED;
}

/* the loader's page: one whole update of its cache, as the loader writes it (the sequence odd while it is written) */
static void
publish(int soc, int c)
{
	struct loader_battery *cache = (struct loader_battery *)(void *)(loader_page + (CACHE_PA & (PAGE - 1)));

	cache->magic = LOADER_BATTERY_MAGIC;
	cache->version = LOADER_BATTERY_VERSION;
	cache->size = sizeof(*cache);
	cache->sequence++;
	cache->flags = LOADER_BATTERY_VALID | LOADER_BATTERY_PRESENT | LOADER_BATTERY_VOLTAGE_VALID | LOADER_BATTERY_CHARGER_PRESENT;
	cache->soc_percent = soc;
	cache->voltage_mv = 3900;
	cache->current_ma = -300;
	cache->temperature_c = c;
	cache->charger_action = 7;
	cache->polls++;
	cache->sequence++;
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* ---- scenarios ------------------------------------------------------------------------------------------ */

static int
ask_for(uint32_t permille)
{
	return fake_dev_write("hakios-torch", &permille, sizeof(permille));
}

static void
start(const char *args)
{
	phone();
	boot_args = args;
	hakios_battery_init();
	hakios_battery_pmic_init();
	hakios_torch_init();
}

/* the PMIC's gauge gives the battery, with its temperature live (battery_native_temp=1): lit at the ask, dark at 0 */
static void
pmic_live_lights(void)
{
	publish(60, 30);
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=1 battery_native_temp=1 torch=3 torch_max_s=120");
	WAIT_FOR(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, 3000);
	CHECK(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, "the gauge is not the battery's source (source %d)", battery_source);
	CHECK(!hakios_battery_went_quiet() && hakios_battery_temperature() == 30, "the best known 30 C, live: went quiet %d, temperature %d",
	    hakios_battery_went_quiet(), hakios_battery_temperature());
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	ask_for(1000);
	WAIT_FOR(module_lit(), 3000);
	CHECK(module_lit(), "not lit with the temperature live: %s", log_text);
	ask_for(0);
	WAIT_FOR(!module_lit(), 3000);
	CHECK(!module_lit() && mod[PERIPHERAL_FLASH].writes > 0, "not dark again after 0 (%u writes)", mod[PERIPHERAL_FLASH].writes);
}

/* the gauge without a live temperature (its default): the loader's 30 C was known, and now is not: the light stays dark */
static void
pmic_no_live_temperature_stays_dark(void)
{
	publish(60, 30);
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=1 torch=3 torch_max_s=120");
	WAIT_FOR(hakios_battery_temperature() == 30, 3000);     /* (known from the loader, before the gauge takes over) */
	WAIT_FOR(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, 3000);
	CHECK(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, "the gauge is not the source (source %d)", battery_source);
	CHECK(hakios_battery_went_quiet(), "the gauge gives no live temperature, and that is not said as quiet");
	ask_for(1000);
	usleep(300 * 1000);
	CHECK(!module_lit(), "lit without a live temperature");
	CHECK(mod[PERIPHERAL_FLASH].writes == 0, "%u writes to the flash module without a live temperature", mod[PERIPHERAL_FLASH].writes);
}

/* the loader's temperature of 45 C: too hot, and the light is not lit (torch=2: once) */
static void
too_hot_is_dark(void)
{
	publish(60, 45);
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=0 torch=2 torch_secs=1");
	WAIT_FOR(logged("torch: done"), 3000);
	CHECK(logged("not lit: the battery is at 45 C"), "not refused for the heat: %s", log_text);
	CHECK(!module_lit() && mod[PERIPHERAL_FLASH].writes == 0, "lit or written (%u writes)", mod[PERIPHERAL_FLASH].writes);
}

/* the loader's source lit with a temperature known, then silent for a minute: dark, and no level taken after that */
static void
silent_source_goes_dark(void)
{
	publish(60, 30);
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=0 torch=3 torch_max_s=120");
	WAIT_FOR(hakios_battery_temperature() == 30, 3000);
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	ask_for(1000);
	WAIT_FOR(module_lit(), 3000);
	CHECK(module_lit(), "lit: %s", log_text);
	/* (no more of the loader's cache: nothing new for a minute of the phone's clock) */
	WAIT_FOR(!module_lit(), 3000);
	CHECK(!module_lit() && hakios_battery_went_quiet(), "not dark once the source is silent for a minute");
	CHECK(ask_for(500) == ENXIO, "a level after the guard gave up: not refused");
}

/* the source silent before the light was asked for: the first level is refused -- not taken and then given up on */
static void
refused_level_is_refused(void)
{
	publish(60, 30);
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=0 torch=3 torch_max_s=120");
	WAIT_FOR(hakios_battery_temperature() == 30, 3000);
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	usleep(20 * 1000);
	/* (silent for a minute of the phone's clock, with the light out: nothing looks at it until a level is asked for) */
	WAIT_FOR(hakios_battery_went_quiet(), 3000);
	CHECK(hakios_battery_went_quiet(), "the source did not go quiet");
	CHECK(ask_for(0) == 0, "off is refused: whatever the battery says, off must be taken");
	CHECK(ask_for(500) == ENXIO, "the first level after the source went quiet is accepted, and iOS is told the light is on");
	usleep(200 * 1000);
	CHECK(!module_lit() && mod[PERIPHERAL_FLASH].writes == 0, "lit or written (%u writes)", mod[PERIPHERAL_FLASH].writes);
}

/* the gauge's own temperature, live and too hot: dark */
static void
pmic_hot_is_dark(void)
{
	publish(60, 46);                        /* the best known: 46 C, over the flashlight's limit (45 C) */
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=1 battery_native_temp=1 torch=3 torch_max_s=120");
	WAIT_FOR(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, 3000);
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	ask_for(1000);
	usleep(300 * 1000);
	CHECK(!module_lit() && mod[PERIPHERAL_FLASH].writes == 0, "lit at the gauge's 46 C (%u writes)", mod[PERIPHERAL_FLASH].writes);
}

/* the phone as it is used, no boot-arg: the measured temperature lights it, 45 C puts it out */
static void
measured_lights_and_heat_puts_out(void)
{
	publish(60, 30);
	adc_answers = true;
	adc_dc = 301;
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=1 torch=3 torch_max_s=120");
	WAIT_FOR(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, 3000);
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	CHECK(ask_for(1000) == 0, "refused at 30.1 C");
	WAIT_FOR(module_lit(), 3000);
	CHECK(module_lit(), "not lit at 30.1 C: %s", log_text);
	adc_dc = 452;
	WAIT_FOR(!module_lit(), 3000);
	CHECK(!module_lit() && logged("OFF: the battery is at 45 C"), "lit at 45.2 C: %s", log_text);
	CHECK(ask_for(500) == ENXIO, "taken at 45 C");
}

/* ... and one that can no longer be measured puts it out too */
static void
measured_then_lost(void)
{
	publish(60, 30);
	adc_answers = true;
	adc_dc = 301;
	start("battery=1 battery_shared_pa=0x9f6c0140 battery_native=1 torch=3 torch_max_s=120");
	WAIT_FOR(battery_source == HAKIOS_BATTERY_SOURCE_PMIC, 3000);
	WAIT_FOR(logged("THE LIGHT IS DARWIN'S"), 3000);
	ask_for(1000);
	WAIT_FOR(module_lit(), 3000);
	CHECK(module_lit(), "not lit: %s", log_text);
	adc_answers = false;
	WAIT_FOR(!module_lit(), 3000);
	CHECK(!module_lit(), "lit with the temperature lost");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "pmic_live_lights", pmic_live_lights },
		{ "pmic_no_live_temperature_stays_dark", pmic_no_live_temperature_stays_dark },
		{ "too_hot_is_dark", too_hot_is_dark },
		{ "silent_source_goes_dark", silent_source_goes_dark },
		{ "refused_level_is_refused", refused_level_is_refused },
		{ "pmic_hot_is_dark", pmic_hot_is_dark },
		{ "measured_lights_and_heat_puts_out", measured_lights_and_heat_puts_out },
		{ "measured_then_lost", measured_then_lost },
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
			fprintf(stderr, "%-36s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
