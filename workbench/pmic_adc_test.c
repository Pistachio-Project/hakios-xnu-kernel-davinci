/*
 * The battery's temperature measured by the PMIC's ADC (drivers/board/pmic_adc.c) and the PMICs' interrupts (pmic_irq.c), unchanged,
 * on the arbiter's model with an ADC behind it that takes a while to convert, and the arbiter's line as a level interrupt.
 *
 *   pmic_adc_test SCENARIO      one scenario a process: the drivers keep their state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#include "spmi_line.h"

uint32_t hakios_test_rd(vm_offset_t address) { return spmi_model_rd(address); }
void hakios_test_wr(vm_offset_t address, uint32_t value) { spmi_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/pmic_irq.c"
#define say adc_say
#include "board/pmic_adc.c"
#undef say

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the ADC ------------------------------------------------------------------------------------------------- */

static struct spmi_peripheral adc = { .interrupts = true }, keys = { .interrupts = true };
static struct { uint8_t reg, value; } wrote[64];
static unsigned nwrote, asked;
static uint32_t answers[16], nanswers;          /* the codes of the conversions, in order; the last one goes on */
static volatile bool no_end;                    /* a conversion that does not end */
static volatile unsigned convert_us = 1000;

static void *
converts(void *number)
{
	const unsigned n = (unsigned)(uintptr_t)number;
	uint32_t code = answers[n < nanswers ? n : nanswers - 1];

	usleep(convert_us);
	pthread_mutex_lock(&spmi.lock);
	adc.reg[0x50] = (uint8_t)code;
	adc.reg[0x51] = (uint8_t)(code >> 8);
	adc.reg[0x08] = 0x01;
	spmi_raise_locked(&adc, 1);
	pthread_mutex_unlock(&spmi.lock);
	return NULL;
}

static void
adc_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	pthread_t t;

	if (nwrote < 64) {
		wrote[nwrote].reg = reg;
		wrote[nwrote++].value = value;
	}
	p->reg[reg] = value;
	if (reg == 0x47 && (value & 0x80)) {
		p->reg[0x08] = 0x02;            /* (asked for, not ended) */
		if (p->reg[0x44] != 0x4a || !(p->reg[0x46] & 0x80)) {
			failures++;
			fprintf(stderr, "FAIL: asked of input %#x, the ADC %s\n", p->reg[0x44], p->reg[0x46] & 0x80 ? "on" : "off");
		}
		if (!no_end && pthread_create(&t, NULL, converts, (void *)(uintptr_t)asked) == 0) {
			pthread_detach(t);
		}
		asked++;
	}
}

static void
phone(uint32_t code)
{
	const struct hakios_board *b;

	board = "phone-keys";
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	adc.id = b->qgauge.adc;
	adc.written = adc_written;
	keys.id = b->buttons.pon;
	spmi_channel(3, &adc, 3);               /* another system's, first, as the tables have */
	spmi_channel(4, &adc, spmi.ee);
	spmi_channel(9, &adc, 1);
	spmi_channel(12, &keys, spmi.ee);
	spmi.map[4] |= 1u << 24;
	spmi.map[12] |= 1u << 24;
	adc.reg[0x04] = 0x08;
	adc.reg[0x42] = 0x83;                   /* (bits that are not the request's: to be kept) */
	adc.reg[0x43] = 0x85;
	adc.reg[0x45] = 0xf7;
	answers[0] = code;
	nanswers = 1;
}

static uint64_t
ms_now(void)
{
	return mach_absolute_time() / 1000000;
}

#define C25             14450u                  /* 25.0 C (Android's arithmetic, worked by hand from its table) */

/* ---- scenarios ---------------------------------------------------------------------------------------------- */

/* Android's own arithmetic, and what is no temperature */
static void
arithmetic(void)
{
	static const struct { uint32_t code; int dc; } known[] = { { 5000, 618 }, { C25, 250 }, { 20000, 90 }, { 27000, -218 } };
	int dc = 0, before = 2000;

	for (unsigned i = 0; i < 4; i++) {
		CHECK(padc_battery_dc(known[i].code, &dc) && dc == known[i].dc, "code %u: %d, wanted %d", known[i].code, dc, known[i].dc);
	}
	for (uint32_t code = 0; code <= 0x7fff; code++) {
		if (padc_battery_dc(code, &dc)) {
			CHECK(dc <= before && dc >= -400 && dc <= 980, "code %u: %d after %d", code, dc, before);
			before = dc;
		}
	}
	CHECK(before == -400, "the coldest is %d", before);
	CHECK(!padc_battery_dc(0, &dc) && !padc_battery_dc(0x70e4, &dc) && !padc_battery_dc(0x7fff, &dc) && !padc_battery_dc(0x8000, &dc) &&
	    !padc_battery_dc(0xffff, &dc), "shorted, not there, and no conversion are no temperature");
}

/* what is written, in order, and nothing else; the answer by the interrupt, a second one too */
static void
measured(void)
{
	static const struct { uint8_t reg, value; } want[] = { { 0x11, 1 }, { 0x12, 1 }, { 0x13, 0 },
		{ 0x42, 0x9b }, { 0x43, 0x80 }, { 0x44, 0x4a }, { 0x45, 0xf2 }, { 0x46, 0x80 }, { 0x47, 0x80 } };
	uint64_t t0 = ms_now();
	int dc = 0;

	phone(C25);
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "25.0 C read as %d: %s", dc, log_text);
	CHECK(ms_now() - t0 < 60, "%u ms for a conversion of 1 ms", (unsigned)(ms_now() - t0));
	CHECK(nwrote == 9, "%u registers written", nwrote);
	for (unsigned i = 0; i < 9 && i < nwrote; i++) {
		CHECK(wrote[i].reg == want[i].reg && wrote[i].value == want[i].value, "write %u: %#x <- %#x, wanted %#x <- %#x", i, wrote[i].reg,
		    wrote[i].value, want[i].reg, want[i].value);
	}
	for (unsigned i = 0; i < 20; i++) {
		CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "read %u: %d", i, dc);
	}
	CHECK(eoc.count == 21 && eoc_on && asked == 21, "%llu interrupts of %u conversions", (unsigned long long)eoc.count, asked);
	CHECK(line_calls < 21 * 3, "the handler ran %u times for 21 interrupts", line_calls);
	CHECK(spmi.denied == 0 && spmi.elsewhere == 0, "%u refused, %u elsewhere", spmi.denied, spmi.elsewhere);
}

/* the interrupt never comes: the answer is found by looking, and after three the waiting for it ends */
static void
no_interrupt(void)
{
	uint64_t t0;
	int dc = 0;

	phone(C25);
	line_cut = true;
	for (unsigned i = 0; i < 3; i++) {
		CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "without the interrupt: %d", dc);
	}
	CHECK(!eoc_on && adc.enabled == 0, "still waited for, or enabled (%#x)", adc.enabled);
	t0 = ms_now();
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250 && ms_now() - t0 < 60, "by looking: %d in %u ms", dc, (unsigned)(ms_now() - t0));
}

/* the ADC is another system's to write to: nothing is written, nothing is known */
static void
not_ours(void)
{
	int dc = 77;

	phone(C25);
	spmi.owner[4] = (uint8_t)(spmi.ee + 1);
	CHECK(!hakios_pmic_adc_battery(&dc) && dc == 77 && spmi.writes == 0 && spmi.denied == 0, "%u writes, %u refused", spmi.writes, spmi.denied);
}

/* ... only its interrupts are: measured by looking */
static void
interrupts_not_ours(void)
{
	int dc = 0;

	phone(C25);
	spmi.map[4] &= ~(1u << 24);
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250 && !eoc_on && line_handler == NULL, "%d: %s", dc, log_text);
}

static void
off_when_told(void)
{
	int dc = 0;

	phone(C25);
	boot_args = "battery_adc=0";
	CHECK(!hakios_pmic_adc_battery(&dc) && spmi.transfers == 0, "%u transfers", spmi.transfers);
}

/* a conversion that never ends: given up on in time, and the next one is not taken in by the late end of it */
static void
never_ends(void)
{
	uint64_t t0 = ms_now();
	int dc = 0;

	phone(C25);
	no_end = true;
	CHECK(!hakios_pmic_adc_battery(&dc) && logged("did not end"), "said: %s", log_text);
	CHECK(ms_now() - t0 < 500, "%u ms", (unsigned)(ms_now() - t0));
	no_end = false;
	spmi_raise(&adc, 1);                    /* (its end, late) */
	usleep(5000);
	convert_us = 20000;
	adc.reg[0x50] = adc.reg[0x51] = 0;
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "after it: %d", dc);
}

/* a thermistor that is not there is not 25 C */
static void
no_thermistor(void)
{
	int dc = 77;

	phone(0x70e0);
	CHECK(!hakios_pmic_adc_battery(&dc) && dc == 77 && logged("the thermistor is not there"), "%d: %s", dc, log_text);
	answers[0] = 0x8000;
	CHECK(!hakios_pmic_adc_battery(&dc) && dc == 77, "no conversion: %d", dc);
}

/* one wild reading is measured again; a real jump is believed at the second look */
static void
a_jump(void)
{
	int dc = 0;

	phone(C25);
	answers[1] = 5000;                      /* (61.8 C once) */
	answers[2] = C25;
	answers[3] = answers[4] = 5000;
	nanswers = 5;
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "%d", dc);
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250 && asked == 3, "a wild one taken: %d after %u", dc, asked);
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 618 && asked == 5, "a real one not taken: %d after %u", dc, asked);
}

/* the very first read dropped: found at the next look, not lost for the whole run */
static void
dropped_first_read(void)
{
	int dc = 0;

	phone(C25);
	spmi.drop_reads = 1;
	CHECK(!hakios_pmic_adc_battery(&dc) && logged("is not reached"), "said: %s", log_text);
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "after it: %d", dc);
}

/* transfers the arbiter dropped: the measurement is made again */
static void
dropped_transfers(void)
{
	int dc = 0;

	phone(C25);
	CHECK(hakios_pmic_adc_battery(&dc), "the first");
	spmi.drop_writes = 1;
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "a dropped write: %d", dc);
	spmi.drop_reads = 1;
	CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "a dropped read: %d", dc);
}

/* a dropped write of the latch's clearing must not end the interrupts for good */
static void
dropped_latch_clear(void)
{
	struct hakios_pmic_irq key = { .name = "a key", .mask = 1, .rising = 1, .falling = 1, .event = &key };
	struct hakios_pmic_irq *const w[] = { &key };
	struct hakios_spmi a;

	phone(C25);
	CHECK(hakios_spmi_map(&a) && hakios_pmic_irq_on(&key, &a, 12) == NULL, "on");
	for (unsigned i = 0; i < 4; i++) {
		spmi_raise(&keys, 1);
		usleep(2000);
		spmi.drop_writes = 1;
		CHECK(hakios_pmic_irq_wait(w, 1, 200), "edge %u is lost", i);
	}
}

/* the keys and the ADC on the one line: each gets its own, none of the other's, while the other is busy */
static struct hakios_pmic_irq key = { .name = "a key", .mask = 3, .rising = 3, .falling = 3, .event = &key };
static volatile unsigned key_woken;
static volatile bool key_stop;
static void *
key_thread(void *unused)
{
	struct hakios_pmic_irq *const w[] = { &key };

	while (!key_stop) {
		key_woken += hakios_pmic_irq_wait(w, 1, 50);
	}
	return unused;
}

static void
shared_line(void)
{
	struct hakios_spmi a;
	pthread_t t;
	int dc = 0;

	phone(C25);
	CHECK(hakios_spmi_map(&a) && hakios_pmic_irq_on(&key, &a, 12) == NULL, "the keys' interrupt");
	CHECK(pthread_create(&t, NULL, key_thread, NULL) == 0, "a thread");
	for (unsigned i = 0; i < 50; i++) {
		unsigned before = key_woken;

		if (i % 2) {
			spmi_raise(&keys, (uint8_t)(1 + i % 3));
		}
		CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "measurement %u: %d", i, dc);
		for (unsigned ms = 0; i % 2 && key_woken == before && ms < 200; ms++) {
			usleep(1000);
		}
		CHECK(key_woken == before + i % 2, "turn %u: the keys woken %u times", i, key_woken - before);
	}
	CHECK(eoc.count == 50 && eoc_on, "%llu ends of 50", (unsigned long long)eoc.count);
	key_stop = true;
	pthread_join(t, NULL);
}

/* the line held high by nobody known: masked after a while, said, and the temperature still measured */
static void
a_storm(void)
{
	int dc = 0;

	phone(C25);
	CHECK(hakios_pmic_adc_battery(&dc), "the first");
	line_stuck = true;
	usleep(50000);
	CHECK(line_masked && line_calls < 1000, "not masked after %u calls", line_calls);
	for (unsigned i = 0; i < 4; i++) {
		CHECK(hakios_pmic_adc_battery(&dc) && dc == 250, "in the storm: %d", dc);
	}
	CHECK(logged("from nobody known"), "said: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "arithmetic", arithmetic }, { "measured", measured }, { "no_interrupt", no_interrupt }, { "not_ours", not_ours },
		{ "interrupts_not_ours", interrupts_not_ours }, { "off_when_told", off_when_told }, { "never_ends", never_ends },
		{ "no_thermistor", no_thermistor }, { "a_jump", a_jump }, { "dropped_transfers", dropped_transfers }, { "dropped_first_read", dropped_first_read },
		{ "dropped_latch_clear", dropped_latch_clear }, { "shared_line", shared_line }, { "a_storm", a_storm },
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
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
