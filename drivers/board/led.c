/*
 * The notification light: the Mi 9T's two LEDs on the PM6150L's tri-LED module ("qcom,tri-led" at d000, SPMI slave 5),
 * driven by two of its LPGs ("qcom,pwm-lpg" at b100, its look-up table at b000). The LPG runs a breathing pattern by
 * itself, on the PMIC's clock: no processor is woken while it breathes.
 *
 * Boot-arg led=N (default 0, off): 1 a look, reading only, 2 also a self test, 3 also /dev/hakios-led and breathing.
 *
 *   led=1      a look, reading only: the channels of the arbiter, who may write through them, the registers
 *   led=2      ... and a self test: each LED on for 1 s at 10 % duty (green first, then blue), then off
 *   led=3      /dev/hakios-led takes a 32-bit number, 1: a notification, 0: none any more. While there is one and
 *              the display is off both LEDs breathe; the display on puts them out (the backlight's driver says when)
 *
 * From Android's device tree of this phone (phone-live.dts, qcom,pm6150l@5: leds@d000, pwms@b100): red (the first
 * LPG) is "disabled" and never touched here; green ("left") is tri-LED source 1 on the second LPG (b200), blue
 * ("right") source 2 on the third (b300). Where the two sit on the phone is UNCONFIRMED (the self test shows it).
 * The breathing is the tree's: qcom,lut-patterns 0..13..0 % (27 entries), 70 ms a step, pause 30 steps at the low end
 * and 2 at the high one, PWM period 1 ms. No duty here is above that pattern's 13 % (Android's own go to 100 %).
 *
 * Registers and their order: the vendor's drivers/pwm/pwm-qti-lpg.c and drivers/leds/leds-qti-tri-led.c
 * (MiCode/Xiaomi_Kernel_OpenSource, davinci-p-oss, c218005); the line numbers below are theirs (lpg.c, led.c).
 * The clock settings of a 1 ms period are what lpg.c's __qpnp_lpg_calc_pwm_period() (:466-:540) picks.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

static uint32_t level;
static bool leaving, writing, broken;

HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"
#include "spmi.h"

/* the four peripherals, by the high byte of their registers; the PMIC is the flashlight's (board: torch { }) */
enum { TRILED, GREEN, BLUE, LUT, PERIPHERALS };
static const uint8_t bytes_of[PERIPHERALS] = { 0xd0, 0xb2, 0xb3, 0xb0 };

/* led.c:25-:36 */
#define TRILED_TYPE_REG         0x04
#define TRILED_SUBTYPE_REG      0x05
#define TRILED_TYPE             0x19
#define TRILED_EN_CTL           0x46
#define TRILED_GREEN            0x40            /* bit 7 - source (led.c:176) */
#define TRILED_BLUE             0x20
/* lpg.c:34-:104 */
#define LPG_SUBTYPE             0x05
#define  SUBTYPE_PWM            0x0b            /* the size bit is bit 2 there, bit 4 in the others (lpg.c:311-:317) */
#define LPG_PATTERN_CONFIG      0x40
#define LPG_SIZE_CLK            0x41
#define LPG_PREDIV_CLK          0x42
#define LPG_TYPE_CONFIG         0x43            /* [5]: glitch removal */
#define LPG_VALUE_LSB           0x44
#define LPG_VALUE_MSB           0x45
#define LPG_ENABLE              0x46
#define  ENABLE_MASK            0x86            /* [7] out, [2] from the value (0: the table), [1] the ramp */
#define  ENABLE_FIXED           0x84
#define  ENABLE_RAMP            0x82
#define LPG_SYNC                0x47
#define LPG_STEP_MS_LSB         0x50
#define LPG_STEP_MS_MSB         0x51
#define LPG_PAUSE_HI            0x52
#define LPG_PAUSE_LO            0x54
#define LPG_HI_INDEX            0x56
#define LPG_LO_INDEX            0x57
#define LUT_FIRST               0x42            /* two bytes an entry */
#define LUT_RAMP_CONTROL        0xc8            /* a bit per LPG starts its ramp (lpg.c:797) */

#define PREDIV_CLK_1MS          0x43            /* predivider 5, exponent 3; with 19.2 MHz and 9 bits: 1.07 ms */
#define PWM_FULL                512             /* 9 bits */
#define SELF_TEST_PERCENT       10

static const uint8_t pattern[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
	12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 };
#define STEPS                   (sizeof(pattern) / sizeof(pattern[0]))

static struct hakios_spmi arb;
static struct {
	bool found, ours;
	uint16_t channel;
	vm_offset_t write;
} p[PERIPHERALS];

static volatile uint32_t pending, dark;

/* at the run's end the others are stopped, perhaps holding the bus */
static void
lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
unlock(void)
{
	if (!leaving) {
		hakios_spmi_unlock();
	}
}

static bool
get(int which, uint8_t reg, uint8_t *value)
{
	const char *problem = "no channel";

	for (int tries = 0; p[which].found && tries < 3; tries++) {
		lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, p[which].channel), reg, value, 1);
		unlock();
		if (problem == NULL) {
			return true;
		}
	}
	say("led: reading %#x%02x: %s\n", bytes_of[which], reg, problem);
	return false;
}

static bool
send(int which, uint8_t reg, uint8_t value)
{
	const char *problem = "not ours to write through";

	for (int tries = 0; p[which].write != 0 && tries < 3; tries++) {
		lock();
		problem = hakios_spmi_write(p[which].write, reg, value);
		unlock();
		if (problem == NULL) {
			return true;
		}
	}
	say("led: %#x%02x <- %#x: %s\n", bytes_of[which], reg, value, problem);
	return false;
}

/* the bits of `mask' written and read back */
static bool
put(int which, uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now = 0, back = 0;

	if (mask != 0xff && !get(which, reg, &now)) {
		return false;
	}
	value = (uint8_t)((now & ~mask) | (value & mask));
	if (!send(which, reg, value) || !get(which, reg, &back)) {
		return false;
	}
	if ((back ^ value) & mask) {
		say("led: %#x%02x <- %#x, but it reads %#x\n", bytes_of[which], reg, value, back);
		return false;
	}
	return true;
}

/*
 * Out: the tri-LED's two switches first, then the two LPGs; all of it tried whatever failed, or was given up on.
 */
static bool
off(void)
{
	bool ok = put(TRILED, TRILED_EN_CTL, TRILED_GREEN | TRILED_BLUE, 0);

	/* not read, so not written above: the whole register, blind */
	if (!ok) {
		(void)send(TRILED, TRILED_EN_CTL, 0);
	}
	for (int i = GREEN; i <= BLUE; i++) {
		ok = put(i, LPG_ENABLE, ENABLE_MASK, 0) & ok;
		ok = put(i, LPG_TYPE_CONFIG, 0x20, 0) & ok;
	}
	if (!ok) {
		say("led: THE LIGHT IS NOT SEEN TO GO OUT\n");
	}
	return ok;
}

/* the PWM's clock: 19.2 MHz, 9 bits (lpg.c:287-:345) */
static bool
clock_of(int i)
{
	uint8_t subtype = 0;

	if (!get(i, LPG_SUBTYPE, &subtype)) {
		return false;
	}
	return put(i, LPG_SIZE_CLK, subtype == SUBTYPE_PWM ? 0x07 : 0x13, subtype == SUBTYPE_PWM ? 0x07 : 0x13) &&
	       put(i, LPG_PREDIV_CLK, 0x67, PREDIV_CLK_1MS);
}

static bool
steady(int i, uint32_t percent)
{
	uint32_t value = PWM_FULL * percent / 100;

	/* (SYNC clears itself: not read back) */
	return clock_of(i) && put(i, LPG_VALUE_LSB, 0xff, (uint8_t)value) && put(i, LPG_VALUE_MSB, 0x01, (uint8_t)(value >> 8)) &&
	       send(i, LPG_SYNC, 0x01) && put(i, LPG_TYPE_CONFIG, 0x20, 0x20) && put(i, LPG_ENABLE, ENABLE_MASK, ENABLE_FIXED) &&
	       put(TRILED, TRILED_EN_CTL, i == GREEN ? TRILED_GREEN : TRILED_BLUE, 0xff);
}

/* both together, as the table's pattern (lpg.c:347-:470, :744-:805; the tri-LED's enable after, led.c:176-:234) */
static bool
breathe(void)
{
	for (unsigned n = 0; n < STEPS; n++) {
		uint32_t value = PWM_FULL * pattern[n] / 100;

		/* (not read back: the vendor compares nothing here, and whether the table reads is UNCONFIRMED) */
		if (!send(LUT, (uint8_t)(LUT_FIRST + 2 * n), (uint8_t)value) ||
		    !send(LUT, (uint8_t)(LUT_FIRST + 2 * n + 1), (uint8_t)(value >> 8))) {
			return false;
		}
	}
	for (int i = GREEN; i <= BLUE; i++) {
		/* pause at both ends, repeat, low to high (lpg.c:439-:455) */
		if (!clock_of(i) || !put(i, LPG_STEP_MS_LSB, 0xff, 70) || !put(i, LPG_STEP_MS_MSB, 0xff, 0) ||
		    !put(i, LPG_HI_INDEX, 0x3f, STEPS - 1) || !put(i, LPG_LO_INDEX, 0x3f, 0) || !put(i, LPG_PAUSE_HI, 0xff, 2) ||
		    !put(i, LPG_PAUSE_LO, 0xff, 30) || !put(i, LPG_PATTERN_CONFIG, 0x1f, 0x1b) ||
		    !put(i, LPG_TYPE_CONFIG, 0x20, 0x20) || !put(i, LPG_ENABLE, ENABLE_MASK, ENABLE_RAMP)) {
			return false;
		}
	}
	/* (the ramps of the second and third LPG started at once; not read back: the vendor only writes it) */
	return send(LUT, LUT_RAMP_CONTROL, 0x06) && put(TRILED, TRILED_EN_CTL, TRILED_GREEN | TRILED_BLUE, 0xff);
}

/* false once the run's end has the light: nothing more is to be written */
static bool
begin(void)
{
	__atomic_store_n(&writing, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&writing, false, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
end(void)
{
	__atomic_store_n(&writing, false, __ATOMIC_SEQ_CST);
}

/* ---- led=3 ----------------------------------------------------------------------------------------- */

static void
poke(void)
{
	thread_wakeup((event_t)&pending);
}

/* from the backlight's driver, at every change between a lit and a dark display */
void
hakios_led_screen(bool screen_off)
{
	dark = screen_off;
	poke();
}

static int
led_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value;
	int error;

	if (broken) {
		return ENXIO;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(value)) {
		return EINVAL;
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(value)) {
		if ((error = uiomove((caddr_t)&value, sizeof(value), uio)) != 0) {
			return error;
		}
		/* (the node is anyone's to write: a line only at a change) */
		if (pending != (value != 0)) {
			pending = value != 0;
			say("led: %s\n", pending ? "a notification" : "no notification any more");
		}
		poke();
	}
	return 0;
}

static int
led_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *proc)
{
	return 0;
}

static const struct cdevsw led_cdevsw = {
	.d_open = led_open, .d_close = led_open, .d_read = eno_rdwrt, .d_write = led_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
serve(void)
{
	bool lit = false;
	int major = cdevsw_add(-1, &led_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-led") == NULL) {
		say("led: /dev/hakios-led cannot be made\n");
		return;
	}
	say("led: /dev/hakios-led: breathing while there is a notification and the display is off\n");
	while (!broken) {
		bool want = pending && dark;

		if (want != lit) {
			bool ok;

			if (!begin()) {
				return;
			}
			ok = want ? breathe() : off();
			if (!ok) {
				(void)off();
				broken = true;
			}
			end();
			say("led: %s\n", !ok ? "a write failed: given up on for the rest of the run" : want ? "breathing" : "off");
			lit = want;
			continue;
		}
		/* (declared first, then looked again: a poke in between wakes it) */
		assert_wait((event_t)&pending, THREAD_UNINT);
		if ((pending && dark) != lit) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- the start ------------------------------------------------------------------------------------- */

/* shortcut: the PMIC's slave from torch { flash }, the blocks and channels this phone's; a board section of its own
 * when a second phone has such a light. */
static void
find(void)
{
	uint16_t slave = hakios_board()->torch.flash & 0xf00;

	for (int i = 0; i < PERIPHERALS; i++) {
		for (uint32_t n = 0; n < arb.channels; n++) {
			uint32_t map = hakios_spmi_channel_map(&arb, n);
			bool ours;

			if (map == 0 || SPMI_ID_OF(map) != (slave | bytes_of[i])) {
				continue;
			}
			ours = hakios_spmi_channel_owner(&arb, n) == arb.system;
			if (!p[i].found || ours) {
				p[i].found = true;
				p[i].ours = ours;
				p[i].channel = (uint16_t)n;
			}
		}
		say("led: %#x: %s\n", slave | bytes_of[i], !p[i].found ? "no channel of the arbiter" :
		    p[i].ours ? "ours to write through" : "another system's to write");
	}
}

static void
led_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t type = 0, sub = 0, en = 0;

	say("led: level %u: %s\n", level, level == 1 ? "a look, reading only" : level == 2 ? "the self test" :
	    "the light for Darwin");
	if (!hakios_spmi_map(&arb)) {
		say("led: PMIC arbiter version %#x, not 5, 7 or 8: nothing done\n", arb.version);
		goto out;
	}
	find();
	if (!get(TRILED, TRILED_TYPE_REG, &type) || !get(TRILED, TRILED_SUBTYPE_REG, &sub) || !get(TRILED, TRILED_EN_CTL, &en)) {
		goto out;
	}
	say("led: the tri-LED module says type %#x (0x19 expected), subtype %#x, enable %#x\n", type, sub, en);
	for (int i = GREEN; i <= BLUE; i++) {
		uint8_t subtype = 0, clk = 0, enable = 0;

		if (!get(i, LPG_SUBTYPE, &subtype) || !get(i, LPG_SIZE_CLK, &clk) || !get(i, LPG_ENABLE, &enable)) {
			goto out;
		}
		say("led: LPG at %#x00: subtype %#x, size and clock %#x, enable %#x\n", bytes_of[i], subtype, clk, enable);
	}
	if (type != TRILED_TYPE || level < 2) {
		goto out;
	}
	for (int i = 0; i < PERIPHERALS; i++) {
		if (!p[i].ours) {
			say("led: not ours to write through: nothing written\n");
			goto out;
		}
		p[i].write = hakios_spmi_map_write(&arb, p[i].channel);
	}
	if (level == 3) {
		serve();
		goto out;
	}
	for (int i = GREEN; i <= BLUE; i++) {
		bool ok;

		if (!begin()) {
			goto out;
		}
		ok = steady(i, SELF_TEST_PERCENT);
		end();
		say("led: self test: %s %s\n", i == GREEN ? "green (\"left\")" : "blue (\"right\")", ok ? "ON for 1 s" : "FAILED");
		(void)hakios_wait_ms(1000, leaving);
		if (!begin()) {
			goto out;
		}
		ok = off() && ok;
		end();
		if (!ok) {
			break;
		}
		say("led: self test: off\n");
	}
out:
	say("led: done\n");
	thread_terminate(current_thread());
}

void
hakios_led_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("led", &level, sizeof(level)) || level == 0) {
		level = 0;
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_LED_PM6150L)) {
		say("led: disabled: this board's board.dts lists no \"led-pm6150l\"\n");
		level = 0;
		return;
	}
	if (hakios_board()->spmi.core == 0 || hakios_board()->spmi.channels == 0 || hakios_board()->torch.flash == 0) {
		say("led: disabled: needs spmi { } with channels in the SoC file and torch { flash } in the board file\n");
		level = 0;
		return;
	}
	level = level > 3 ? 3 : level;
	if (kernel_thread_start(led_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the PMIC keeps running a pattern by itself, so it is put out. */
void
hakios_led_quiesce(void)
{
	if (level < 2 || p[BLUE].write == 0) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&writing, __ATOMIC_SEQ_CST); i++) {
		(void)hakios_wait_ms(1, leaving);
	}
	say("led: at the run's end: %s\n", off() ? "off" : "COULD NOT BE SWITCHED OFF");
}
