/*
 * The camera probe (drivers/board/camera_probe_sm7150.c) on the Mi 9T's board, against models of the SoC's pins
 * with a sensor on each bus, the PMIC arbiter with the tele's supply switch, RPMh, camcc and the GCC. A sensor
 * answers its chip ID only while its supplies, clock and reset are as they must be. What is tested: nothing
 * without the boot-arg; both IDs read; everything off again, also when the sensor does not answer or RPMh or the
 * PMIC fails; the BOB and the pop-up motor's and front sensor's pins never touched.
 *
 *   camera_probe_test SCENARIO
 */
#include <unistd.h>

#include "fakekernel.h"

static unsigned sda_pin = 19, scl_pin = 20, id_address = 0x36;
#define I2C_DEVICE_SDA          sda_pin
#define I2C_DEVICE_SCL          scl_pin
#define I2C_DEVICE_ADDRESS      id_address
#include "i2c_device_model.h"
#include "rsc_model.h"
#include "spmi_model.h"

extern char log_text[];

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size);

void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }
void hakios_spmi_lock(void) { }
void hakios_spmi_unlock(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/camera_probe_sm7150.c"
#include "cmd_db_image.h"

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys == hakios_board()->rpmh.cmd_db ? (vm_offset_t)image.bytes : phys;
}

/* camcc and the GCC: registers that keep what is written; a branch says it is off while it is not enabled */
static uint32_t camcc_regs[CAMCC_SIZE / 4], gcc_regs[0x10000 / 4];
static unsigned gcc_at;

#define L16     0x40000u
#define L9      0x40100u
#define S8      0x40200u
static struct { uint32_t mv, mode, enable; } l16, l9, s8;
static struct spmi_peripheral gpio8 = { .id = 0x4c7 };
static bool rpmh_dies_at_l9, pmic_stuck, tlmm_forbidden;

static void
rpmh_take(uint32_t address, uint32_t data)
{
	__typeof__(l16) *r = (address & ~0xfu) == L16 ? &l16 : (address & ~0xfu) == L9 ? &l9 : (address & ~0xfu) == S8 ? &s8 : NULL;

	if (r == NULL) {
		abort();        /* a resource that is none of the three (the BOB, above all) */
	}
	*((address & 0xf) == 0 ? &r->mv : (address & 0xf) == 4 ? &r->enable : &r->mode) = data;
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a >= (hakios_board()->clocks.camcc) && a < (hakios_board()->clocks.camcc) + CAMCC_SIZE) {
		return camcc_regs[(a - (hakios_board()->clocks.camcc)) / 4];
	}
	if (a >= gcc_at && a < gcc_at + sizeof(gcc_regs)) {
		return gcc_regs[(a - gcc_at) / 4];
	}
	if (a == hakios_board()->rpmh.rsc) {
		return 0x00020000;      /* RSC_DRV_ID: version 2 */
	}
	if (a > hakios_board()->rpmh.rsc && a < hakios_board()->rpmh.rsc + 0x10000) {
		return rsc_model_rd(a);
	}
	if (spmi_model_has(a)) {
		return spmi_model_rd(a);
	}
	i2c_device_looked_at(a);
	return tlmm_model_rd(a);
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (a >= (hakios_board()->clocks.camcc) && a < (hakios_board()->clocks.camcc) + CAMCC_SIZE) {
		uint32_t o = (uint32_t)(a - (hakios_board()->clocks.camcc));

		if (o == TITAN_TOP_GDSCR) {
			v = (v & GDSC_COLLAPSE) ? v & ~GDSC_ON : v | GDSC_ON;
		} else if (o == MCLK_CMD(1) || o == MCLK_CMD(3)) {
			v &= ~RCG_UPDATE;
		} else if (o == MCLK_CBCR(1) || o == MCLK_CBCR(3)) {
			v = (v & CBCR_ENABLE) ? v & ~CBCR_OFF : v | CBCR_OFF;
		}
		camcc_regs[o / 4] = v;
		return;
	}
	if (a >= gcc_at && a < gcc_at + sizeof(gcc_regs)) {
		gcc_regs[(a - gcc_at) / 4] = v;
		return;
	}
	if (a >= hakios_board()->rpmh.rsc && a < hakios_board()->rpmh.rsc + 0x10000) {
		unsigned before = rsc.triggers;

		rsc.sends = 0;
		rsc_model_wr(a, v);
		if (rsc.triggers != before) {
			for (unsigned i = 0; i < rsc.sends; i++) {
				if (rpmh_dies_at_l9 && rsc.sent[i].address == L9 && rsc.sent[i].data != 0) {
					rsc.irq_status = 0;     /* no answer (what was sent may still be taken) */
				}
				rpmh_take(rsc.sent[i].address, rsc.sent[i].data);
			}
		}
		return;
	}
	if (spmi_model_has(a)) {
		spmi_model_wr(a, v);
		return;
	}
	/* the only pins: the two buses, the two resets, MCLKs and enable */
	static const unsigned ours[] = { 19, 20, 24, 16, 27, 28, 25, 14, 29 };
	bool mine = false;

	for (unsigned i = 0; i < sizeof(ours) / sizeof(ours[0]); i++) {
		uint32_t at = hakios_tlmm_offset(hakios_board(), ours[i]);

		mine |= a - model.base == at || a - model.base == at + 4;
	}
	tlmm_forbidden |= !mine;
	tlmm_model_wr(a, v);
}

static bool
pin_high(unsigned pin)
{
	return (model.cfg[pin] & 1u << 9) && (model.io[pin] & 2);
}

/* the sensor's ID, only when it is powered and clocked: the register's address is the two bytes written */
static uint8_t id_low;
static unsigned ids_given;

static void
sensor_written(uint8_t reg __unused, uint8_t value)
{
	id_low = value;
}

static uint8_t
sensor_read(uint8_t at __unused)
{
	bool tele = id_address == 0x36;
	unsigned n = ids_given++, reg = (unsigned)device.number << 8 | id_low;
	bool powered = l16.enable && l16.mv == 1800 && l9.enable && l9.mv == 2950 && s8.mv == 1352 && s8.enable &&
	    pin_high(tele ? 24 : 25) && (camcc_regs[MCLK_CBCR(tele ? 3 : 1) / 4] & CBCR_ENABLE) &&
	    (tele ? spmi_get(&gpio8, 0x44) == 0x80 && spmi_get(&gpio8, 0x46) == 0x80 : pin_high(29));
	static const uint8_t tele_id[3] = { 0x00, 0x88, 0x5a }, ultra_id[2] = { 0x30, 0xc6 };

	if (!powered) {
		return 0;
	}
	return tele ? (reg == 0x300a && n < 3 ? tele_id[n] : 0) : (reg == 0x0000 && n < 2 ? ultra_id[n] : 0);
}

/* the ultra-wide's bus, once the tele is powered down (its reset pin back to an input) */
static void
watch(void)
{
	if (sda_pin == 19 && strstr(log_text, "OV8856 (tele): powered down")) {
		sda_pin = 27;
		scl_pin = 28;
		id_address = 0x10;
		ids_given = 0;
		memset(&device, 0, sizeof(device));
		device.written = sensor_written;
		device.read = sensor_read;
		device.was_sda = device.was_scl = true;
		model.input[27] = model.input[28] = true;
	}
	changed();
}

static void
spmi_write_seen(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	if (!(pmic_stuck && reg == 0x46 && value == 0x80)) {
		p->reg[reg] = value;
	}
}

static void
phone(const char *args)
{
	static const uint32_t tiles[3] = { 0x00100000, 0x00500000, 0x00900000 };
	static const struct resource rails[] = { { "ldoa16", L16, NULL, 0 }, { "ldoc9", L9, NULL, 0 }, { "smpc8", S8, NULL, 0 } };
	const struct hakios_board *b;

	board = "davinci";
	boot_args = args;
	fake_delay_divisor = 1000;
	b = hakios_board();
	tlmm_model_tiled(b->pins.tlmm, tiles, b->pins.tile_of, b->pins.gpios);
	model.input[19] = model.input[20] = model.input[27] = model.input[28] = true;
	model.after_write = watch;
	device.written = sensor_written;
	device.read = sensor_read;
	device.was_sda = device.was_scl = true;
	gcc_at = b->clocks.gcc;
	rsc.base = b->rpmh.rsc + b->rpmh.tcs_offset;
	empty();
	slave(0, 4, rails, 3);
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.observer = b->spmi.observer;
	spmi.channels = b->spmi.channels;
	gpio8.reg[0x04] = 0x10;
	gpio8.reg[0x05] = 0x10;
	gpio8.reg[0x41] = 1;            /* as found: something to put back */
	gpio8.written = spmi_write_seen;
	spmi_channel(3, &gpio8, b->spmi.ee);
}

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n%s", __FILE__, __LINE__, #cond, log_text); } } while (0)

static void
all_off(void)
{
	static const unsigned pins[] = { 19, 20, 24, 16, 27, 28, 25, 14, 29 };

	CHECK(!l16.enable && !l9.enable);
	CHECK(spmi_get(&gpio8, 0x46) == 0 && spmi_get(&gpio8, 0x44) == 0 && spmi_get(&gpio8, 0x41) == 1);
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		CHECK(model.cfg[pins[i]] == 0 && (model.io[pins[i]] & 2) == 0);
	}
	CHECK(!(camcc_regs[MCLK_CBCR(1) / 4] & CBCR_ENABLE) && !(camcc_regs[MCLK_CBCR(3) / 4] & CBCR_ENABLE));
	CHECK(!(camcc_regs[TITAN_TOP_GDSCR / 4] & GDSC_ON));
	CHECK(gcc_regs[GCC_CAMERA_AHB / 4] == 0 && gcc_regs[GCC_CAMERA_XO / 4] == 0);
	CHECK(!tlmm_forbidden && device.driven_high == 0 && model.elsewhere == 0);
}

int
main(int argc, char **argv)
{
	const char *s = argc > 1 ? argv[1] : NULL;

	if (s == NULL) {
		printf("off both deaf rpmh pmic\n");
		return 0;
	}
	if (strcmp(s, "off") == 0) {
		phone("");
		hakios_camera_probe_init();
		usleep(20000);
		CHECK(model.writes == 0 && rsc.writes == 0 && log_text[0] == 0);
		return failures != 0;
	}
	phone("cam_probe=1");
	device.absent = strcmp(s, "deaf") == 0;
	rpmh_dies_at_l9 = strcmp(s, "rpmh") == 0;
	pmic_stuck = strcmp(s, "pmic") == 0;
	probe();
	if (strcmp(s, "both") == 0) {
		CHECK(strstr(log_text, "chip id 0x00885a at 0x36 register 0x300a: as expected") != NULL);
		CHECK(strstr(log_text, "chip id 0x30c6 at 0x10 register 0x0000: as expected") != NULL);
	} else if (strcmp(s, "deaf") == 0) {
		CHECK(strstr(log_text, "nobody answers at 0x36") != NULL);
	} else {
		CHECK(strstr(log_text, "OV8856 (tele): the power-up failed") != NULL);
	}
	CHECK(strstr(log_text, "cameraprobe: done") != NULL);
	all_off();
	CHECK(spmi.elsewhere == 0 && rsc.elsewhere == 0);
	return failures != 0;
}
