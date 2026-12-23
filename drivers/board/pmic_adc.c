/*
 * The battery's temperature, measured: one conversion of its thermistor by the PMIC's ADC (a PMIC5's "adc5"; the PM6150's
 * at 0x3100 of slave 0, board file: qgauge { adc }). The ADC measures only when asked, and asking is a write, so this is the
 * one file of the battery's that writes: the ADC's request registers, which hold for one conversion and are lost with the
 * power. No charger and no fuel gauge register is named here.
 *
 * As Android does it (drivers/iio/adc/qcom-spmi-adc5.c, adc_configure() and adc_do_conversion(), with the channel's properties
 * of the Mi 9T's device tree: vadc@3100, bat_therm):
 *   0x42 DIG_PARAM      calibration by the timer, ratiometric, decimation 840     (old & ~0x7c) | 0x18
 *   0x43 FAST_AVG       one sample                                              old & ~0x07
 *   0x44 CH_SEL         the battery's thermistor with the 100k pull-up          0x4a
 *   0x45 DELAY          200 us for the input to settle                          (old & ~0x0f) | 0x02
 *   0x46 EN_CTL1        the ADC on                                              old | 0x80
 *   0x47 CONV_REQ       go                                                      0x80
 * then its interrupt (bit 0, "end of conversion", rising; board/pmic_irq.c) within 100 ms, else looks at the status 10 ms apart
 * (Android's 30 at the most, here three: a conversion takes 7 ms at the most); 0x08 STATUS1 bits [1:0] are 1 when it is done; 0x50 and 0x51 the code, 0x8000 for none.
 * Not as Android does it: the status is looked at after the interrupt too, and a thermistor that is not there is said to be
 * unknown, not 25 C. Like its gauge driver (qpnp-qg.c): a reading 5 C away from the one before is measured once more.
 *
 * Boot-arg battery_adc=0: no measurement (the temperature is then the one of the start, and said not to be live).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>        /* hakios_spmi_lock() */
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(true)

#include "mmio.h"
#include "pmic_irq.h"
#include "pmic_adc_core.h"

#define ADC_TYPE                0x04
#define ADC_STATUS1             0x08
#define ADC_DIG_PARAM           0x42
#define ADC_CONV_REQ            0x47
#define ADC_DATA0               0x50
#define ADC_BATTERY_THERM       0x4a
#define ADC_IRQ_MS              100
#define ADC_LOOKS               3
#define ADC_LOOK_MS             10
#define IRQ_MISSES_MAX          3

static LCK_GRP_DECLARE(pmic_adc_grp, "hakios-pmic-adc");
static LCK_MTX_DECLARE(pmic_adc_lock, &pmic_adc_grp);    /* a conversion at a time */
static struct hakios_spmi adc_arb;
static vm_offset_t adc_read_chan, adc_write_chan;
static enum { ADC_NEW, ADC_READY, ADC_NONE } adc_state;
static struct hakios_pmic_irq eoc = { .name = "the ADC's end of conversion", .mask = 1, .rising = 1, .event = &eoc };
static bool eoc_on;
static unsigned eoc_missed;             /* conversions in a row that ended without it */
static unsigned long long conversions, no_answers;
static int last_dc;
static bool have_last;

static const char *
adc_get(uint8_t reg, uint8_t *bytes, uint32_t n)
{
	const char *problem;

	hakios_spmi_lock();
	problem = hakios_spmi_read(adc_read_chan, reg, bytes, n);
	hakios_spmi_unlock();
	return problem;
}

static const char *
adc_put(uint8_t reg, uint8_t value)
{
	const char *problem;

	hakios_spmi_lock();
	problem = hakios_spmi_write(adc_write_chan, reg, value);
	hakios_spmi_unlock();
	return problem;
}

/* find the ADC and its interrupt; nothing is written to the ADC but its interrupt's setup */
static void
adc_start(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t want = 1, channel = 0;
	const char *problem = NULL;
	uint8_t kind[2] = { 0 };
	bool found = false;
	static unsigned unreached;

	adc_state = ADC_NONE;
	PE_parse_boot_argn("battery_adc", &want, sizeof(want));
	if (want == 0 || board == NULL || board->qgauge.adc == 0 || !hakios_spmi_map(&adc_arb)) {
		return;
	}
	for (uint32_t n = 0; n < adc_arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&adc_arb, n);

		if (map != 0 && SPMI_ID_OF(map) == board->qgauge.adc && hakios_spmi_channel_owner(&adc_arb, n) == adc_arb.system) {
			channel = n;
			found = true;
		}
	}
	if (!found) {
		say("pmic_adc: no channel of the arbiter lets this system write to the ADC (%#x): the battery's temperature is not measured\n",
		    board->qgauge.adc);
		return;
	}
	adc_read_chan = hakios_spmi_observer(&adc_arb, channel);
	adc_write_chan = hakios_spmi_map_write(&adc_arb, channel);
	if (adc_write_chan == 0 || (problem = adc_get(ADC_TYPE, kind, 2)) != NULL) {
		adc_state = adc_write_chan != 0 && ++unreached < 3 ? ADC_NEW : ADC_NONE;        /* (a transfer that was dropped: at the next look) */
		say("pmic_adc: the ADC is not reached: %s\n", problem != NULL ? problem : "no write channels in the SoC file");
		return;
	}
	problem = hakios_pmic_irq_on(&eoc, &adc_arb, channel);
	eoc_on = problem == NULL;
	adc_state = ADC_READY;
	say("pmic_adc: the ADC %#x (type %#x/%#x) on channel %u measures the battery's temperature; its end of conversion %s%s\n",
	    board->qgauge.adc, kind[0], kind[1], channel, eoc_on ? "is an interrupt" : "is looked for: ", eoc_on ? "" : problem);
}

/* one conversion of `input': its code, or what went wrong */
static const char *
convert(uint8_t input, uint32_t *code)
{
	struct hakios_pmic_irq *const wait_for[] = { &eoc };
	const char *problem;
	uint8_t b[5], status = 0, data[2];
	bool came = false, done = false;

	if ((problem = adc_get(ADC_DIG_PARAM, b, 5)) != NULL) {
		return problem;
	}
	b[0] = (uint8_t)((b[0] & ~0x7c) | 0x18);
	b[1] &= (uint8_t)~0x07;
	b[2] = input;
	b[3] = (uint8_t)((b[3] & ~0x0f) | 0x02);
	b[4] |= 0x80;
	for (unsigned i = 0; i < 5; i++) {
		if ((problem = adc_put((uint8_t)(ADC_DIG_PARAM + i), b[i])) != NULL) {
			return problem;
		}
	}
	if (eoc_on) {
		(void)hakios_pmic_irq_wait(wait_for, 1, 0);     /* (one of a conversion given up on is not this one's) */
	}
	if ((problem = adc_put(ADC_CONV_REQ, 0x80)) != NULL) {
		return problem;
	}
	conversions++;
	if (eoc_on) {
		came = hakios_pmic_irq_wait(wait_for, 1, ADC_IRQ_MS);
	}
	for (unsigned look = 0; !done && look <= ADC_LOOKS; look++) {
		if (look != 0 || !eoc_on) {
			delay_for_interval(ADC_LOOK_MS, NSEC_PER_MSEC);
		}
		if ((problem = adc_get(ADC_STATUS1, &status, 1)) != NULL) {
			return problem;
		}
		done = (status & 3) == 1;
	}
	if (!done) {
		return "the conversion did not end";
	}
	if (eoc_on) {
		eoc_missed = came ? 0 : eoc_missed + 1;
		if (eoc_missed >= IRQ_MISSES_MAX) {
			eoc_on = false;
			hakios_pmic_irq_off(&eoc);
			say("pmic_adc: %u conversions in a row ended without their interrupt (%llu came): looked for from here on\n", eoc_missed, eoc.count);
		}
	}
	if ((problem = adc_get(ADC_DATA0, data, 2)) != NULL) {
		return problem;
	}
	*code = data[0] | (uint32_t)data[1] << 8;
	return NULL;
}

/*
 * The battery's temperature now, in tenths of a degree; false when it is not known. It sleeps (some milliseconds, 260 at the most):
 * for a thread, not under a spin lock.
 */
bool
hakios_pmic_adc_battery(int *dc)
{
	const char *problem = NULL;
	uint32_t code = 0;
	int now = 0;
	bool ok = false;

	lck_mtx_lock(&pmic_adc_lock);
	if (adc_state == ADC_NEW) {
		adc_start();
	}
	if (adc_state == ADC_READY) {
		for (unsigned turn = 0; turn < 2; turn++) {
			problem = convert(ADC_BATTERY_THERM, &code);
			ok = problem == NULL && padc_battery_dc(code, &now);
			if (ok && (!have_last || (now - last_dc <= 50 && last_dc - now <= 50))) {
				break;
			}
			/* (failed, or far from the last one: once more, and what that says is taken) */
		}
		if (ok) {
			if (!have_last || conversions % 24 == 0) {        /* (once in two minutes: is the interrupt still what ends them?) */
				say("pmic_adc: the battery is at %s%d.%d C (code %#x; %llu interrupts of %llu conversions)\n", now < 0 ? "-" : "",
				    (now < 0 ? -now : now) / 10, (now < 0 ? -now : now) % 10, code, eoc.count, conversions);
			}
			last_dc = now;
			have_last = true;
			*dc = now;
		} else if (no_answers++ < 5 || no_answers % 100 == 0) {
			say("pmic_adc: no temperature: %s (code %#x), %llu failed\n", problem != NULL ? problem : "no battery's: the thermistor is not there?",
			    code, no_answers);
		}
	}
	lck_mtx_unlock(&pmic_adc_lock);
	return ok;
}
