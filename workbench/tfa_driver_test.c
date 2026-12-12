/*
 * The Mi 9T's speaker amplifier (drivers/board/tfa9874.h, inside drivers/board/speaker.c), run as a host program against the
 * model of the SoC's pins with one TFA9874 on them (i2c_device_model.h: address 0x34, registers of two bytes, on gpio53/54;
 * its reset on gpio12). What is tested is what keeps a speaker safe on the first run of a kernel nobody has heard play:
 *
 *   - every write that reaches the chip is a line of the script (fw/tfa9874.seq, the copy below), in the script's order;
 *   - the chip is held in reset (gpio12 high) at once on: nobody answering, the wrong chip, a register of [check] that is
 *     not what Android's was (nothing is powered up then: the only write is [prepare]'s power-down), a fault bit of [ok]
 *     while it plays, the run's end, and a panic's way out -- also one that comes while [prepare] runs;
 *   - with no volume field the samples are turned down at least 30 dB (hakios_tfa_soft_below()), whatever is asked;
 *   - the script's parser refuses a write in [check] or [ok] (sections run while nothing may change) and a script with
 *     no [stop].
 *
 *   tfa_driver_test SCENARIO     one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

#define I2C_DEVICE_SDA          53
#define I2C_DEVICE_SCL          54
#define I2C_DEVICE_ADDRESS      0x34
#include "i2c_device_model.h"

extern char log_text[];

#define AS_FOUND        (1u << 2 | 3u)          /* the bus's pins: the serial engine's function, pulled up */
#define RESET_PIN       12

uint32_t
hakios_test_rd(vm_offset_t address)
{
	i2c_device_looked_at(address);
	return tlmm_model_rd(address);
}

void hakios_test_wr(vm_offset_t address, uint32_t value) { tlmm_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys __unused, vm_size_t size __unused) { return 0; }

/* every 16-bit write the chip took, in order */
static struct { uint8_t reg; uint16_t value; } writes[64];
static unsigned write_count;
static uint8_t high_byte;

/* the model's registers are bytes 2r and 2r + 1 of 256: a register from 0x80 on shares bytes with one under it (none of
 * the script's registers collide: 0xee, 0xef, 0xf0, 0xf5 land on 0x6e, 0x6f, 0x70, 0x75, which it does not use) */
static void
reg16(uint8_t reg, uint16_t value)
{
	device.reg[(uint8_t)(reg * 2)] = (uint8_t)(value >> 8);
	device.reg[(uint8_t)(reg * 2 + 1)] = (uint8_t)value;
}

static uint16_t
reg16_of(uint8_t reg)
{
	return (uint16_t)(device.reg[(uint8_t)(reg * 2)] << 8 | device.reg[(uint8_t)(reg * 2 + 1)]);
}

static bool fault_after_start;          /* the status register loses its "running" bits once the amplifier is up */

static void
chip_written(uint8_t index, uint8_t value)
{
	device.reg[index] = value;
	if (!(index & 1)) {
		high_byte = value;
		return;
	}
	if (write_count < sizeof(writes) / sizeof(writes[0])) {
		writes[write_count].reg = 0;
		/* (the register's number from the byte's index: the script's registers are found by their aliases) */
		for (unsigned r = 0; r < 256; r++) {
			if ((uint8_t)(r * 2 + 1) == index) {
				writes[write_count].reg = (uint8_t)r;
				if (r == 0x00 || r == 0xee || r == 0xef) {
					break;
				}
			}
		}
		writes[write_count].value = (uint16_t)(high_byte << 8 | value);
		write_count++;
	}
	/* the amplifier enabled (register 0 bit 3, bit 0 clear): its status reports it running, as Android's trace read */
	if (index == 1) {
		uint16_t control = reg16_of(0x00);

		reg16(0x14, (control & 0x0009) == 0x0008 && !fault_after_start ? 0x0038 : 0x0000);
	}
}

/* The script itself, as tools/tfa-trace2seq.py writes it from Android's trace (firmware/davinci/fw/tfa9874.seq). */
static const char script[] =
	"# tfa9874.seq (the test's copy)\n"
	"[prepare]\n"
	"w 0x00 0x0011\n"
	"\n"
	"[check]\n"
	"expect 0x01 0xffff 0x0004\n"
	"expect 0x20 0xffff 0x2890\n"
	"expect 0x21 0xffff 0xc1f1\n"
	"expect 0x22 0xffff 0x047c\n"
	"expect 0xf0 0xffff 0x0003\n"
	"expect 0xf5 0xffff 0x1a2f\n"
	"\n"
	"[start]\n"
	"w 0x00 0x0010\n"
	"w 0x00 0x0018\n"
	"wait 5\n"
	"expect 0x00 0x0018 0x0018 200\n"
	"expect 0x14 0x0038 0x0038 200\n"
	"w 0xee 0x0001\n"
	"w 0xef 0x0001\n"
	"\n"
	"[stop]\n"
	"w 0x00 0x0019\n"
	"w 0x00 0x0011\n"
	"\n"
	"[ok]\n"
	"expect 0x00 0x0018 0x0018\n"
	"expect 0x14 0x0038 0x0038\n";

/* the board: an SM7150 with the audio DSP's feature and no Awinic amplifiers (the Mi 9T's), on a test phone's pins */
#include "board/board.c"
static bool
tfa_test_has(uint32_t feature)
{
	if (feature == HAKIOS_HAS_ADSP_SM7150) {
		return true;
	}
	if (feature == HAKIOS_HAS_SPEAKER_AW88261) {
		return false;
	}
	return hakios_board_has(feature);
}

void hakios_speaker_init(void);
void hakios_speaker_quiesce(void);

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define get speaker_get
#define put speaker_put
#define hakios_board_has(feature) tfa_test_has(feature)
#include "board/speaker.c"
#undef hakios_board_has
#undef get
#undef put

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* gpio12 an output driven high: the chip held in reset, no sound from it */
static bool
in_reset(void)
{
	return (model.cfg[RESET_PIN] & 1u << 9) && (model.io[RESET_PIN] & 2);
}

/* the phone: the chip at rest with the values Android's trace read before it powered the amplifier up */
static void
phone(void)
{
	board = "phone-video";
	fake_delay_divisor = 5;
	tlmm_model_at(hakios_board()->pins.tlmm);
	model.after_write = changed;
	model.cfg[I2C_DEVICE_SDA] = model.cfg[I2C_DEVICE_SCL] = AS_FOUND;
	device.wide = true;
	device.written = chip_written;
	reg16(0x00, 0x0011);
	reg16(0x01, 0x0004);
	reg16(0x03, 0x0a74);    /* (the revision register: its low byte 0x74 is a TFA9874's) */
	reg16(0x14, 0x0000);
	reg16(0x20, 0x2890);
	reg16(0x21, 0xc1f1);
	reg16(0x22, 0x047c);
	reg16(0xf0, 0x0003);
	reg16(0xf5, 0x1a2f);
	lines();
	device.was_sda = device.was_scl = true;
}

static bool
written(unsigned i, uint8_t reg, uint16_t value)
{
	return i < write_count && writes[i].reg == reg && writes[i].value == value;
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* prepared, checked, started, faded (in software), healthy, stopped: exactly the script's writes, and the reset at the end */
static void
played(void)
{
	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "prepared: %s", log_text);
	CHECK(!in_reset(), "the reset let go once the chip is prepared");
	CHECK(write_count == 1 && written(0, 0x00, 0x0011), "the only write so far is [prepare]'s power-down: %u writes", write_count);
	CHECK(hakios_tfa_soft_below() >= 240, "the samples are 30 dB down before anything starts: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_start(), "started: %s", log_text);
	CHECK(write_count == 5 && written(1, 0x00, 0x0010) && written(2, 0x00, 0x0018) && written(3, 0xee, 0x0001) &&
	    written(4, 0xef, 0x0001), "[start]'s writes, in its order: %u writes", write_count);
	CHECK(hakios_speaker_volume(0, 0), "a volume");
	CHECK(hakios_tfa_soft_below() == 240, "asked for Android's full level, the samples stay 30 dB down: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_volume(400, 0) && hakios_tfa_soft_below() == 400, "quieter is allowed: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_healthy(), "[ok] holds while it plays");
	hakios_speaker_stop();
	CHECK(write_count == 7 && written(5, 0x00, 0x0019) && written(6, 0x00, 0x0011), "[stop]'s writes: %u writes", write_count);
	CHECK(in_reset(), "held in reset at the end");
}

/* a register of [check] is not what Android's was: nothing is powered up, the chip goes back into reset */
static void
set_up_differently(void)
{
	phone();
	reg16(0x20, 0x2891);
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1 && written(0, 0x00, 0x0011), "nothing written but [prepare]'s power-down: %u writes", write_count);
	CHECK(logged("expect 0x20 & 0xffff == 0x2890: read 0x2891: NOT SO"), "the log says which register differs");
	CHECK(logged("expect 0xf5 & 0xffff == 0x1a2f: read 0x1a2f"), "and reads the rest of [check] too, for the log");
	CHECK(!hakios_speaker_start(), "and it cannot be started");
	CHECK(write_count == 1, "still nothing written: %u", write_count);
}

/* tfa_check=0: the old path, [check] left out (the same difference powers it up) */
static void
check_left_out(void)
{
	phone();
	boot_args = "tfa_check=0";
	reg16(0x20, 0x2891);
	CHECK(hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "prepared with tfa_check=0");
	CHECK(logged("tfa_check=0: [check] (6 reads) left out"), "the log says so");
	hakios_speaker_stop();
	CHECK(in_reset(), "held in reset at the end");
}

/* a script written before [check] existed (the image tree's old copy): with tfa_check on it is refused, not passed as checked */
static void
script_without_check(void)
{
	static const char old[] = "[prepare]\nw 0x00 0x0011\n[start]\nw 0x00 0x0018\n[stop]\nw 0x00 0x0011\n";

	phone();
	CHECK(!hakios_speaker_prepare((const uint8_t *)old, sizeof(old) - 1), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(logged("the script has no [check] section"), "the log says why");
	CHECK(!hakios_speaker_start(), "and it cannot be started");
	boot_args = "tfa_check=0";
	CHECK(hakios_speaker_prepare((const uint8_t *)old, sizeof(old) - 1), "tfa_check=0: prepared as before");
	hakios_speaker_stop();
	CHECK(in_reset(), "held in reset at the end");
}

/* nobody at 0x34 */
static void
nobody(void)
{
	phone();
	device.absent = true;
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 0, "nothing written: %u", write_count);
}

/* another chip answers at 0x34 */
static void
wrong_chip(void)
{
	phone();
	reg16(0x03, 0x1a88);
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 0, "nothing written: %u", write_count);
}

/* the status loses its running bits while it plays: [ok] fails, reset at once */
static void
fault_while_playing(void)
{
	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1) && hakios_speaker_start(), "started");
	reg16(0x14, 0x0018);
	CHECK(!hakios_speaker_healthy(), "the fault is seen");
	CHECK(in_reset(), "held in reset at once");
	CHECK(!hakios_speaker_healthy(), "and not healthy after");
}

/* the amplifier never reports it runs: [start]'s expect fails, reset */
static void
never_runs(void)
{
	phone();
	fault_after_start = true;
	CHECK(hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1), "prepared");
	CHECK(!hakios_speaker_start(), "not started");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 3, "no write after the expect that failed (0xee, 0xef not written): %u", write_count);
}

/* a panic's way out after the reset was let go and before the chip counts as prepared: the reset is driven all the same */
static void
panic_while_preparing(void)
{
	phone();
	tfa_map();
	tfa_reset(false);
	CHECK(!in_reset(), "released");
	hakios_speaker_quiesce();
	CHECK(in_reset(), "held in reset on the way out");
}

/* and on the way out while it plays */
static void
panic_while_playing(void)
{
	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, sizeof(script) - 1) && hakios_speaker_start(), "started");
	hakios_speaker_quiesce();
	CHECK(in_reset(), "held in reset on the way out");
	CHECK(write_count == 5, "no I2C on that path: %u writes", write_count);
}

/* scripts the parser refuses */
static void
scripts_refused(void)
{
	static const char write_in_check[] = "[prepare]\nw 0x00 0x0011\n[check]\nw 0x00 0x0010\n[stop]\nw 0x00 0x0011\n";
	static const char write_in_ok[] = "[prepare]\nw 0x00 0x0011\n[stop]\nw 0x00 0x0011\n[ok]\nm 0x00 0x0008 0x0008\n";
	static const char no_stop[] = "[prepare]\nw 0x00 0x0011\n[start]\nw 0x00 0x0018\n";
	static const char long_wait[] = "[prepare]\nwait 501\n[stop]\nw 0x00 0x0011\n";

	phone();
	CHECK(!tfa_parse((const uint8_t *)write_in_check, sizeof(write_in_check) - 1), "a write in [check]");
	CHECK(!tfa_parse((const uint8_t *)write_in_ok, sizeof(write_in_ok) - 1), "a change in [ok]");
	CHECK(!tfa_parse((const uint8_t *)no_stop, sizeof(no_stop) - 1), "no [stop]");
	CHECK(!tfa_parse((const uint8_t *)long_wait, sizeof(long_wait) - 1), "a wait over 500 ms");
	CHECK(!hakios_speaker_prepare((const uint8_t *)no_stop, sizeof(no_stop) - 1), "not prepared from it");
	CHECK(write_count == 0, "nothing written: %u", write_count);
	CHECK(tfa_parse((const uint8_t *)script, sizeof(script) - 1), "the real one is taken");
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = {
		{ "played", played }, { "set_up_differently", set_up_differently }, { "check_left_out", check_left_out },
		{ "nobody", nobody }, { "wrong_chip", wrong_chip }, { "fault_while_playing", fault_while_playing },
		{ "never_runs", never_runs }, { "panic_while_preparing", panic_while_preparing },
		{ "panic_while_playing", panic_while_playing }, { "scripts_refused", scripts_refused }, { "script_without_check", script_without_check },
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
