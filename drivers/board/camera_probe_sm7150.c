/*
 * The first step of an SM7150's cameras: each rear sensor whose power-up is known is powered, one at a time, its
 * chip ID read over its CCI pins (by hand), and everything is switched off again in the reverse order. No
 * streaming, no CSI, no EEPROM, no OTP, no lens motor. THE POP-UP MOTOR IS NEVER TOUCHED, so the front sensor
 * is left out. Boot-arg cam_probe=1; without it nothing is read or written.
 *
 * The wiring and the supplies are the board's camera-probe { }. The chips:
 *
 *   OV8856 (tele)        slave 0x36, ID 0x00885a, 24 bits at 0x300a (Linux drivers/media/i2c/ov8856.c:27-28;
 *                        sm7150-xiaomi-davinci.dtsi "camera@36" of sm7150-mainline v7.2). Power as
 *                        ov8856_power_on() (:2079-2115): MCLK, reset low 1-2 ms, supplies, reset high, 1.5-1.8 ms.
 *   S5K3L6 (ultra-wide)  ID 0x30 0xc6 at 0x0000 (s5k3l6xx.c:43-46 of the same tree). Power as
 *                        s5k3l6xx_power_on() (:557-603): supplies, 10-20 us, MCLK, 1-1.5 ms, reset high,
 *                        400-800 us, low, 400-800 us, high, 10 ms. UNCONFIRMED: the slave address 0x10 (that
 *                        tree's davinci node is commented out; its rstn-gpios contradicts its own pinctrl and
 *                        Android's tree, which are followed).
 *   IMX582 (main)        left out: its address, chip ID and power sequence are only in Android's module file.
 *   S5K3T2 (front)       left out: likewise, and it is the pop-up one.
 *
 * MCLK is the crystal's 19.2 MHz (Android's camcc-sdmmagpie.c:999-1004, the clock-rates of the sensors' nodes):
 * RCG mclkN at 0x5004 + 0x20 N (:1006-1064), configuration 1 (source 0, divided by 1), branch 0x501c + 0x20 N
 * (:2022-2047); before it titan_top_gdsc (camcc 0xc1c4: sdmmagpie-gdsc.dtsi:144) and the GCC's camera AHB and XO
 * (gcc-sdmmagpie.c:1302-1350). UNCONFIRMED: that no vote for MX is needed at this rate.
 *
 * The supplies are RPMh's (names and voltages: the board). An LDO is voted on at its voltage in high-power
 * mode and voted off afterwards. The buck (smpc8) feeds other rails: its voltage and enable are voted, never an
 * enable, and that vote stays -- it cannot be read back to be undone. The BOB (cam_vana) is the phone's system
 * rail and is not touched at all. The switch of each module's own regulators is a pin of the SoC or a GPIO of
 * the PM6150L (registers: pinctrl-spmi-gpio.c:35-57), put back as found.
 *
 * shortcut: nothing switches off on a panic or a return to the loader in the few tens of milliseconds this
 * takes; add a quiesce when the camera stays powered for longer.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "cmd_db.h"
#include "rpmh.h"
#include "spmi.h"

#define say(...)                hakios_say(__VA_ARGS__)

extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);
extern void hakios_spmi_lock(void);
extern void hakios_spmi_unlock(void);

static vm_offset_t tlmm, camcc, gcc, sequencer;
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"
#include "i2c_gpio.h"

#define CAMCC_SIZE              0x10000u
#define TITAN_TOP_GDSCR         0xc1c4
#define GDSC_COLLAPSE           (1u << 0)
#define GDSC_ON                 (1u << 31)
#define MCLK_CMD(n)             (0x5004 + 0x20 * (n))
#define MCLK_CFG(n)             (MCLK_CMD(n) + 4)
#define MCLK_CBCR(n)            (0x501c + 0x20 * (n))
#define MCLK_FROM_XO            1u      /* source 0, divided by 1 */
#define RCG_UPDATE              (1u << 0)
#define CBCR_ENABLE             (1u << 0)
#define CBCR_OFF                (1u << 31)
#define GCC_CAMERA_AHB          0xb008
#define GCC_CAMERA_XO           0xb02c
#define MCLK_FUNCTION           1       /* cam_mclk (pinctrl-sdmmagpie.c:1285-1290) */
#define LDO_HPM                 7

/* a PMIC GPIO's registers */
#define PGPIO_TYPE              0x04    /* 0x10: a GPIO; the next: 0x10 LV, 0x11 MV */
#define PGPIO_REGS              5
static const uint8_t pgpio_reg[PGPIO_REGS] = {
	0x41,                           /* which supply: 0, VIN0 */
	0x42,                           /* pull: 5, none */
	0x40,                           /* mode: 1, output */
	0x44,                           /* [7] the level, [3:0] the function: 0 normal */
	0x46,                           /* [7] enabled */
};
#define PGPIO_SOURCE            3       /* (the index of 0x44) */
#define PGPIO_HIGH              0x80

struct rail {
	uint32_t address;
	uint16_t mv;
	bool ldo, voted;
};
static struct rail vio, vaux, vdig;

struct sensor {
	const char *    name;
	const struct hakios_probe_sensor *wired;
	uint8_t         address;
	uint16_t        id_register;
	unsigned        id_bytes;
	uint32_t        id;
	bool            samsung;        /* which of the two power sequences */
};

/* what is switched on now, and what it was before */
static struct {
	bool ahb, xo, gdsc, mclk, pins, enable, pgpio;
	uint32_t ahb_was, xo_was, cbcr_was;
	uint32_t cfg[3], io[3];         /* reset, MCLK, enable */
	uint8_t pmic[PGPIO_REGS];
} on;

static struct hakios_spmi arb;
static vm_offset_t pmic_read, pmic_write;
static bool broken;             /* something could not be switched off: nothing more is switched on */

/* ---- RPMh ------------------------------------------------------------------------------------------ */

static bool
rpmh(const uint32_t *address, const uint32_t *data, unsigned count)
{
	const char *problem;

	hakios_rpmh_lock();
	problem = hakios_rpmh_send_rsc(sequencer, hakios_board()->rpmh.tcs_offset, address, data, count);
	hakios_rpmh_unlock();
	if (problem != NULL) {
		say("cameraprobe: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
rail_on(struct rail *r)
{
	const uint32_t address[3] = { r->address, r->address + 8, r->address + 4 };     /* voltage, mode, enable last */
	const uint32_t data[3] = { r->mv, LDO_HPM, 1 };

	r->voted = true;                /* (an unanswered vote may still have been taken: it is taken back too) */
	if (!r->ldo) {                  /* the buck: its voltage and its enable, as Android has it on for the sensors; never voted off (other rails hang on it) */
		const uint32_t buck[2] = { r->address, r->address + 4 }, set[2] = { r->mv, 1 };

		return rpmh(buck, set, 2);
	}
	return rpmh(address, data, 3);
}

static void
rail_off(struct rail *r)
{
	const uint32_t address = r->address + 4, zero = 0;

	if (r->voted && r->ldo && !rpmh(&address, &zero, 1)) {
		say("cameraprobe: a supply's vote could NOT be taken back\n");
		broken = true;
	}
	r->voted = false;
}

/* ---- the PMIC's GPIO ------------------------------------------------------------------------------- */

static bool
pgpio_get(uint8_t reg, uint8_t *value)
{
	const char *problem;

	hakios_spmi_lock();
	problem = hakios_spmi_read(pmic_read, reg, value, 1);
	hakios_spmi_unlock();
	return problem == NULL;
}

/* written and read back */
static bool
pgpio_put(unsigned i, uint8_t value)
{
	const char *problem;
	uint8_t back = 0;

	hakios_spmi_lock();
	problem = hakios_spmi_write(pmic_write, pgpio_reg[i], value);
	hakios_spmi_unlock();
	if (problem != NULL || !pgpio_get(pgpio_reg[i], &back) || back != value) {
		say("cameraprobe: PMIC GPIO register 0x%02x <- 0x%02x: %s (reads 0x%02x)\n", pgpio_reg[i], value,
		    problem != NULL ? problem : "does not read back", back);
		return false;
	}
	return true;
}

/* The channel of that GPIO (slave << 8 | peripheral) that is ours to write, its registers as they are. */
static bool
pgpio_find(uint16_t id)
{
	uint8_t type = 0, subtype = 0;

	if (!hakios_spmi_map(&arb)) {
		say("cameraprobe: the PMIC arbiter is not one this knows\n");
		return false;
	}
	for (uint32_t n = 0; n < arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&arb, n)) != id || hakios_spmi_channel_owner(&arb, n) != arb.system) {
			continue;
		}
		pmic_read = hakios_spmi_observer(&arb, n);
		pmic_write = hakios_spmi_map_write(&arb, n);
		if (pmic_write == 0 || !pgpio_get(PGPIO_TYPE, &type) || !pgpio_get(PGPIO_TYPE + 1, &subtype) ||
		    type != 0x10 || (subtype != 0x10 && subtype != 0x11)) {
			say("cameraprobe: PMIC %#x is not an LV/MV GPIO (type %#x, subtype %#x)\n", id, type, subtype);
			return false;
		}
		for (unsigned i = 0; i < PGPIO_REGS; i++) {
			if (!pgpio_get(pgpio_reg[i], &on.pmic[i])) {
				say("cameraprobe: PMIC GPIO %#x cannot be read\n", id);
				return false;
			}
		}
		return true;
	}
	say("cameraprobe: no channel of ours to PMIC GPIO %#x\n", id);
	return false;
}

/* an output, driven low first, then high (Android's "cam_sensor_*_ldo_en_active": power-source 0, output) */
static bool
pgpio_high(void)
{
	static const uint8_t value[PGPIO_REGS] = { 0, 5, 1, 0, 0x80 };

	on.pgpio = true;
	return pgpio_put(PGPIO_SOURCE, 0) && pgpio_put(0, value[0]) && pgpio_put(1, value[1]) && pgpio_put(2, value[2]) &&
	       pgpio_put(4, value[4]) && pgpio_put(PGPIO_SOURCE, PGPIO_HIGH);
}

static void
pgpio_back(void)
{
	bool ok;

	if (!on.pgpio) {
		return;
	}
	ok = pgpio_put(PGPIO_SOURCE, 0);
	for (unsigned i = PGPIO_REGS; i-- > 0;) {               /* (enable first, the level last) */
		ok &= pgpio_put(i, on.pmic[i]);
	}
	if (!ok) {
		say("cameraprobe: the module's supply switch could NOT be put back\n");
		broken = true;
	}
	on.pgpio = false;
}

/* ---- clocks ---------------------------------------------------------------------------------------- */

static bool
wait_for(vm_offset_t address, uint32_t mask, uint32_t want)
{
	for (unsigned waited = 0; waited < 200; waited += 10) {
		if ((rd(address) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

/* a branch of the GCC switched on if it was off; `was' says what it was */
static bool
gcc_on(uint32_t offset, uint32_t *was, bool *switched)
{
	*was = rd(gcc + offset);
	if (!(*was & CBCR_ENABLE)) {
		*switched = true;
		wr(gcc + offset, *was | CBCR_ENABLE);
	}
	if (offset == GCC_CAMERA_AHB && (*was & (1u << 1))) {   /* gated by the hardware: no halt check (clk-branch.c:90, gcc-sdmmagpie.c) */
		spin_us(10);
		return true;
	}
	if (!wait_for(gcc + offset, CBCR_OFF, 0)) {
		say("cameraprobe: GCC clock 0x%x stays off (%#x)\n", offset, rd(gcc + offset));
		return false;
	}
	return true;
}

static bool
clocks_on(unsigned mclk)
{
	uint32_t gdscr;

	if (!gcc_on(GCC_CAMERA_AHB, &on.ahb_was, &on.ahb) || !gcc_on(GCC_CAMERA_XO, &on.xo_was, &on.xo)) {
		say("cameraprobe: the GCC's camera clocks do not run\n");
		return false;
	}
	gdscr = rd(camcc + TITAN_TOP_GDSCR);
	if ((gdscr & GDSC_COLLAPSE) || !(gdscr & GDSC_ON)) {
		on.gdsc = true;
		wr(camcc + TITAN_TOP_GDSCR, gdscr & ~7u);       /* (HW_CONTROL and SW_OVERRIDE too, gdsc-regulator.c:882) */
		spin_us(1);
		if (!wait_for(camcc + TITAN_TOP_GDSCR, GDSC_ON, GDSC_ON)) {
			say("cameraprobe: the camera's power domain does not come on (%#x)\n", rd(camcc + TITAN_TOP_GDSCR));
			return false;
		}
	}
	wr(camcc + MCLK_CFG(mclk), MCLK_FROM_XO);
	wr(camcc + MCLK_CMD(mclk), rd(camcc + MCLK_CMD(mclk)) | RCG_UPDATE);
	if (!wait_for(camcc + MCLK_CMD(mclk), RCG_UPDATE, 0)) {
		say("cameraprobe: MCLK%u's divider does not take its setting\n", mclk);
		return false;
	}
	on.cbcr_was = rd(camcc + MCLK_CBCR(mclk));
	on.mclk = true;
	wr(camcc + MCLK_CBCR(mclk), on.cbcr_was | CBCR_ENABLE);
	if (!wait_for(camcc + MCLK_CBCR(mclk), CBCR_OFF, 0)) {
		say("cameraprobe: MCLK%u does not run (%#x)\n", mclk, rd(camcc + MCLK_CBCR(mclk)));
		return false;
	}
	return true;
}

static void
mclk_off(unsigned mclk)
{
	if (on.mclk) {
		wr(camcc + MCLK_CBCR(mclk), on.cbcr_was);
		on.mclk = false;
	}
}

static void
domain_off(void)
{
	if (on.gdsc) {
		wr(camcc + TITAN_TOP_GDSCR, rd(camcc + TITAN_TOP_GDSCR) | GDSC_COLLAPSE);
		if (!wait_for(camcc + TITAN_TOP_GDSCR, GDSC_ON, 0)) {
			say("cameraprobe: the camera's power domain stays on (%#x)\n", rd(camcc + TITAN_TOP_GDSCR));
		}
		on.gdsc = false;
	}
	if (on.xo) {
		wr(gcc + GCC_CAMERA_XO, on.xo_was);
		on.xo = false;
	}
	if (on.ahb) {
		wr(gcc + GCC_CAMERA_AHB, on.ahb_was);
		on.ahb = false;
	}
}

/* ---- a sensor -------------------------------------------------------------------------------------- */

static void
save_pin(unsigned i, unsigned pin)
{
	on.cfg[i] = rd(GPIO_CFG(pin));
	on.io[i] = rd(GPIO_IO(pin));
}

static void
restore_pin(unsigned i, unsigned pin)
{
	wr(GPIO_IO(pin), on.io[i] & 2);
	wr(GPIO_CFG(pin), on.cfg[i]);
}

/* the supplies, then the switch of the module's own regulators (Android's order: vio, the 2.95 V, vdig) */
static bool
supplies_on(const struct hakios_probe_sensor *w)
{
	if (!rail_on(&vio) || !rail_on(&vaux) || !rail_on(&vdig)) {
		return false;
	}
	if (w->enable_pmic != 0) {
		if (!pgpio_high()) {
			return false;
		}
	} else {
		on.enable = true;
		gpio_output(w->enable, true, PULL_NONE, 2);
	}
	sleep_us(100);                  /* the module's regulators' ramp (sm7150-xiaomi-davinci.dtsi, camt_dvdd_1p2) */
	return true;
}

static void
supplies_off(const struct hakios_probe_sensor *w)
{
	pgpio_back();
	if (on.enable) {
		gpio_set(w->enable, false);
		restore_pin(2, w->enable);
		on.enable = false;
	}
	rail_off(&vdig);
	rail_off(&vaux);
	rail_off(&vio);
}

static bool
mclk_start(const struct hakios_probe_sensor *w)
{
	if (!clocks_on(w->mclk)) {
		return false;
	}
	gpio_configure(w->mclk_pin, MCLK_FUNCTION, PULL_NONE, 2, false);        /* cam_sensor_mclkN_active */
	return true;
}

static bool
power_up(const struct sensor *s)
{
	const struct hakios_probe_sensor *w = s->wired;

	save_pin(0, w->reset);
	save_pin(1, w->mclk_pin);
	if (w->enable_pmic == 0) {
		save_pin(2, w->enable);
	}
	on.pins = true;
	if (!s->samsung) {
		if (!mclk_start(w)) {
			return false;
		}
		gpio_output(w->reset, false, PULL_NONE, 2);
		sleep_ms(2);
		if (!supplies_on(w)) {
			return false;
		}
		gpio_set(w->reset, true);
		sleep_us(1800);
		return true;
	}
	gpio_output(w->reset, false, PULL_NONE, 2);
	if (!supplies_on(w)) {
		return false;
	}
	sleep_us(20);
	if (!mclk_start(w)) {
		return false;
	}
	sleep_us(1500);
	gpio_set(w->reset, true);
	sleep_us(800);
	gpio_set(w->reset, false);
	sleep_us(800);
	gpio_set(w->reset, true);
	sleep_ms(10);
	return true;
}

/* everything power_up() got to, in the reverse order */
static void
power_down(const struct sensor *s)
{
	const struct hakios_probe_sensor *w = s->wired;

	if (!on.pins) {
		return;
	}
	sleep_us(40);
	gpio_set(w->reset, false);
	if (s->samsung) {
		mclk_off(w->mclk);
		supplies_off(w);
	} else {
		supplies_off(w);
		mclk_off(w->mclk);
	}
	restore_pin(1, w->mclk_pin);
	restore_pin(0, w->reset);
	on.pins = false;
	domain_off();
}

static void
read_id(const struct sensor *s)
{
	struct i2c_gpio bus = { .sda = s->wired->sda, .scl = s->wired->scl };
	uint8_t bytes[3] = { 0 };
	uint32_t id = 0;
	bool answered;

	if (!i2c_gpio_take(&bus)) {
		say("cameraprobe: %s: its bus is not at rest (gpio%u, gpio%u): not touched\n", s->name, bus.sda, bus.scl);
		return;
	}
	i2c_gpio_start(&bus);
	answered = i2c_gpio_write(&bus, (uint8_t)(s->address << 1)) && i2c_gpio_write(&bus, (uint8_t)(s->id_register >> 8)) &&
	    i2c_gpio_write(&bus, (uint8_t)s->id_register);
	if (answered) {
		i2c_gpio_start(&bus);
		answered = i2c_gpio_write(&bus, (uint8_t)(s->address << 1 | 1));
		for (unsigned i = 0; answered && i < s->id_bytes; i++) {
			bytes[i] = i2c_gpio_read(&bus, i + 1 < s->id_bytes);
			id = id << 8 | bytes[i];
		}
	}
	i2c_gpio_stop(&bus);
	i2c_gpio_give_back(&bus);
	if (!answered) {
		say("cameraprobe: %s: nobody answers at 0x%02x\n", s->name, s->address);
		return;
	}
	say("cameraprobe: %s: chip id 0x%0*x at 0x%02x register 0x%04x: %s\n", s->name, (int)(2 * s->id_bytes), id,
	    s->address, s->id_register, id == s->id ? "as expected" : "NOT the expected one");
}

static void
probe_one(const struct sensor *s)
{
	if (broken) {
		say("cameraprobe: %s: left out: something before it could not be switched off\n", s->name);
		return;
	}
	if (s->wired->enable_pmic != 0 && !pgpio_find(s->wired->enable_pmic)) {
		say("cameraprobe: %s: left out: its supply switch cannot be worked\n", s->name);
		return;
	}
	if (power_up(s)) {
		read_id(s);
	} else {
		say("cameraprobe: %s: the power-up failed\n", s->name);
	}
	power_down(s);
	say("cameraprobe: %s: powered down\n", s->name);
}

static bool
rail_find(const struct cmd_db_header *db, const struct hakios_probe_rail *named, struct rail *r)
{
	r->address = hakios_cmd_db_address(db, hakios_board()->rpmh.cmd_db_size, named->name);
	r->mv = named->mv;
	r->ldo = strncmp(named->name, "ldo", 3) == 0;
	if (r->address == 0) {
		say("cameraprobe: RPMh has no resource \"%s\": nothing is powered\n", named->name);
	}
	return r->address != 0;
}

static void
probe(void)
{
	const struct hakios_board *board = hakios_board();
	const struct sensor sensors[] = {
		{ "OV8856 (tele)", &board->camera_probe.ov8856, 0x36, 0x300a, 3, 0x00885a, false },
		{ "S5K3L6 (ultra-wide)", &board->camera_probe.s5k3l6, 0x10, 0x0000, 2, 0x30c6, true },
	};
	const struct cmd_db_header *db;

	say("cameraprobe: IMX582 (main): left out: no power sequence, address or chip id but in Android's module file\n");
	say("cameraprobe: S5K3T2 (front): left out: the pop-up camera; its motor is not driven\n");
	tlmm = ml_io_map(board->pins.tlmm, TLMM_SIZE);
	camcc = ml_io_map(board->clocks.camcc, CAMCC_SIZE);
	gcc = ml_io_map(board->clocks.gcc, 0x10000);
	sequencer = ml_io_map(board->rpmh.rsc, 0x10000);
	db = (const struct cmd_db_header *)ml_io_map(board->rpmh.cmd_db, board->rpmh.cmd_db_size);
	if (tlmm == 0 || camcc == 0 || gcc == 0 || sequencer == 0 || !hakios_cmd_db_valid(db)) {
		say("cameraprobe: the pins, the clocks or RPMh cannot be reached: nothing is powered\n");
		return;
	}
	if (!rail_find(db, &board->camera_probe.vio, &vio) || !rail_find(db, &board->camera_probe.vaux, &vaux) ||
	    !rail_find(db, &board->camera_probe.vdig, &vdig)) {
		return;
	}
	for (unsigned i = 0; i < sizeof(sensors) / sizeof(sensors[0]); i++) {
		probe_one(&sensors[i]);
	}
	say("cameraprobe: done\n");
}

static void
probe_thread(__unused void *parameter, __unused wait_result_t result)
{
	probe();
	thread_terminate(current_thread());
}

void
hakios_camera_probe_init(void)
{
	uint32_t level = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("cam_probe", &level, sizeof(level)) || level == 0) {    /* cam_probe=1: the rear sensors' chip IDs */
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_CAMERA_PROBE_SM7150)) {
		say("cameraprobe: the board does not list \"camera-probe-sm7150\" in features\n");
		return;
	}
	if (kernel_thread_start(probe_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
