/*
 * The Mi 9T's speaker amplifier (drivers/board/tfa9874.h, inside drivers/board/speaker.c), run as a host program against the
 * model of the SoC's pins with one TFA9874 on them (i2c_device_model.h: address 0x34, registers of two bytes, on gpio53/54;
 * its reset on gpio12). What is tested is what keeps a speaker safe on the first run of a kernel nobody has heard play:
 *
 *   - every write that reaches the chip is a line of the script (the real fw/tfa9874.seq, read from the tree), in the
 *     script's order: [prepare]'s power-down, [setup]'s 61 writes (the keys, the tuning of revision 0x0c74, the container's
 *     register lines, the slot size, MANSCONF last), then [start]'s -- and in a run that stops before [start] none of them
 *     powers the chip up (register 0x00 bit 0 stays set);
 *   - [setup] is refused on another silicon revision before any write, an I2C error in it puts the chip into reset, and
 *     tfa_setup=0 leaves it out; the key line's xor is computed from the register it reads;
 *   - the chip is held in reset (gpio12 high) at once on: nobody answering, the wrong chip, a register of [check] that is
 *     not what Android's was (nothing is powered up then: the only write is [prepare]'s power-down), a fault bit of [ok]
 *     while it plays, the run's end, and a panic's way out -- also one that comes while [prepare] runs;
 *   - with no volume field the samples are turned down at least 18 dB (hakios_tfa_soft_below()), whatever is asked;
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
static struct { uint8_t reg; uint16_t value; } writes[512];
static unsigned write_count;
static uint8_t high_byte;

/* the chip's registers, 256 of 16 bits (the model's own bytes are not used: its byte index wraps from register 0x80 on, and
 * the script has registers up to 0xfb; the model gives the register number a transfer named in device.number) */
static uint16_t regs[256];

static void reg16(uint8_t reg, uint16_t value) { regs[reg] = value; }
static uint16_t reg16_of(uint8_t reg) { return regs[reg]; }

static bool fault_after_start;          /* the status register loses its "running" bits once the amplifier is up */
static unsigned fail_after;             /* not 0: nobody answers any more once this many writes were taken */

static void
chip_written(uint8_t index, uint8_t value)
{
	if (!(index & 1)) {
		high_byte = value;
		return;
	}
	regs[device.number] = (uint16_t)(high_byte << 8 | value);
	if (write_count < sizeof(writes) / sizeof(writes[0])) {
		writes[write_count].reg = device.number;
		writes[write_count].value = regs[device.number];
		write_count++;
	}
	if (fail_after != 0 && write_count == fail_after) {
		device.absent = true;
	}
	/* the amplifier enabled (register 0 bit 3, bit 0 clear): its status reports it running, as Android's trace read */
	if (device.number == 0x00) {
		uint16_t control = reg16_of(0x00);

		reg16(0x14, (control & 0x0009) == 0x0008 && !fault_after_start ? 0x00c8 : 0x0000);   /* MANSTATE 9 (operating), DCMODE 1: logs/173158 */
	}
}

static unsigned misread;        /* so many bytes of register 0 read as 0 */

static uint8_t
chip_read(uint8_t index)
{
	if (misread != 0 && device.number == 0x00) {
		misread--;
		return 0;
	}
	return (uint8_t)(index & 1 ? regs[device.number] : regs[device.number] >> 8);
}

/*
 * The script itself: the real firmware/davinci/fw/tfa9874.seq, read from the tree next to this file (a copy would be one more
 * thing to keep in step, and what is tested is what the kernel is given).
 */
static char script[16384];
static size_t script_size;
#define SETUP_WRITES    61              /* the writes of [setup]: 5 keys, 13 tuning, 35 container, 4 profile, 3 slot, 1 MANSCONF */

static bool
script_load(void)
{
	char path[1024];
	const char *slash = strrchr(__FILE__, '/');
	FILE *f;

	snprintf(path, sizeof(path), "%.*s/../firmware/davinci/fw/tfa9874.seq", slash ? (int)(slash - __FILE__) : 1, slash ? __FILE__ : ".");
	f = fopen(path, "r");
	if (f == NULL) {
		fprintf(stderr, "cannot read %s\n", path);
		return false;
	}
	script_size = fread(script, 1, sizeof(script) - 1, f);
	fclose(f);
	return script_size > 0 && script_size < sizeof(script) - 1;
}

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

/*
 * The phone: the chip as our reset leaves it -- its power-on values, from the comments of NXP's tfa9874_specific() (the
 * tuning registers) and what the last run read (0x01, 0x20, 0x21, 0x22 = 0x043c, 0xf0, 0xf5); registers nobody knows the
 * power-on value of are 0 (the script changes only bits of them).
 */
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
	device.read = chip_read;
	memset(regs, 0, sizeof(regs));
	reg16(0x00, 0x0001);
	reg16(0x01, 0x0000);
	reg16(0x02, 0x25c8);
	reg16(0x03, 0x0c74);    /* (the revision register: its low byte 0x74 is a TFA9874's) */
	reg16(0x14, 0x0000);
	reg16(0x20, 0x2890);
	reg16(0x21, 0xc1f1);
	reg16(0x22, 0x043c);
	reg16(0x52, 0x56dc);
	reg16(0x53, 0x001e);
	reg16(0x56, 0x0600);
	reg16(0x61, 0x0198);
	reg16(0x6f, 0x01a3);
	reg16(0x70, 0x06f8);
	reg16(0x73, 0x0045);
	reg16(0x74, 0xcc80);
	reg16(0x75, 0x1138);
	reg16(0x80, 0x0003);
	reg16(0x83, 0x061a);
	reg16(0x84, 0x0021);
	reg16(0xf0, 0x0003);
	reg16(0xf5, 0x1a2f);
	write_count = 0;
	fail_after = 0;
	lines();
	device.was_sda = device.was_scl = true;
}

static bool
written(unsigned i, uint8_t reg, uint16_t value)
{
	return i < write_count && writes[i].reg == reg && writes[i].value == value;
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* no write so far powers the chip up: register 0 keeps its bit 0 (PWDN) */
static bool
never_powered(void)
{
	for (unsigned i = 0; i < write_count; i++) {
		if (writes[i].reg == 0x00 && !(writes[i].value & 1)) {
			return false;
		}
	}
	return true;
}

/* prepared, set up, checked, started, faded (in software), healthy, stopped: exactly the script's writes, and the reset at the end */
static void
played(void)
{
	const unsigned base = 1 + SETUP_WRITES;

	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size), "prepared: %s", log_text);
	CHECK(!in_reset(), "the reset let go once the chip is prepared");
	CHECK(write_count == base && written(0, 0x00, 0x0011), "[prepare]'s power-down and [setup]'s writes: %u writes", write_count);
	CHECK(never_powered(), "nothing so far powered the chip up");
	/* [setup]: the keys (key 1 computed from register 0xfb, which reads 0: 0x5a), then the tuning, in the script's order */
	CHECK(written(1, 0x0f, 0x5a6b) && written(2, 0xa0, 0x005a) && written(3, 0x0f, 0x5a6b) && written(4, 0xa1, 0x005a) &&
	    written(5, 0x0f, 0x0000), "the keys: %u writes", write_count);
	CHECK(written(6, 0x02, 0x22c8) && written(18, 0x84, 0x0081), "the tuning of revision 0x0c74, first and last");
	CHECK(written(base - 1, 0x01, 0x0004), "MANSCONF is the last write of [setup]");
	/* what the chip holds now: the tuning as the container's bit lines leave it, the slot size 31, "I2C configured" */
	CHECK(reg16_of(0x01) == 0x0004 && reg16_of(0x20) == 0x2890 && reg16_of(0x21) == 0xc1f1 && reg16_of(0x22) == 0x047c,
	    "the registers [check] read: 0x%04x 0x%04x 0x%04x 0x%04x", reg16_of(0x01), reg16_of(0x20), reg16_of(0x21), reg16_of(0x22));
	CHECK(reg16_of(0x02) == 0x21e8 && reg16_of(0x74) == 0x5098 && reg16_of(0x83) == 0x0715 && reg16_of(0x23) == 0x0018 &&
	    reg16_of(0x26) == 0x1000, "tuning and container lines: 0x%04x 0x%04x 0x%04x 0x%04x 0x%04x", reg16_of(0x02), reg16_of(0x74),
	    reg16_of(0x83), reg16_of(0x23), reg16_of(0x26));
	CHECK(logged("[setup] done ("), "the log says it is done");
	CHECK(logged("expect 0x03 & 0xffff == 0x0c74: read 0x0c74"), "after the revision was looked at first");
	CHECK(hakios_tfa_soft_below() >= 240, "the samples are 30 dB down before anything starts: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_start(), "started: %s", log_text);
	CHECK(write_count == base + 4 && written(base, 0x00, 0x0010) && written(base + 1, 0x00, 0x0018) &&
	    written(base + 2, 0xee, 0x0001) && written(base + 3, 0xef, 0x0001), "[start]'s writes, in its order: %u writes", write_count);
	CHECK(hakios_speaker_volume(0, 0), "a volume");
	CHECK(hakios_tfa_soft_below() == 144, "asked for Android's full level, the samples stay 18 dB down: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_volume(400, 0) && hakios_tfa_soft_below() == 400, "quieter is allowed: %u", hakios_tfa_soft_below());
	CHECK(hakios_speaker_healthy(), "[ok] holds while it plays");
	hakios_speaker_stop();
	CHECK(write_count == base + 6 && written(base + 4, 0x00, 0x0019) && written(base + 5, 0x00, 0x0011), "[stop]'s writes: %u writes",
	    write_count);
	CHECK(in_reset(), "held in reset at the end");
	/* stopped and held in reset is powered down: healthy (board/sound.c gives the amplifiers up for the run on false) */
	CHECK(hakios_speaker_healthy(), "healthy after the stop");
	/* the next sound after a stop: the reset undid the set-up, so it is done again before [start] (logs/212010-run.log) */
	CHECK(hakios_speaker_start(), "started again after the stop: set up anew");
	CHECK(!in_reset() && hakios_speaker_healthy(), "out of reset, [ok] holds");
	hakios_speaker_stop();
	CHECK(in_reset(), "and held in reset after the second stop");
}

/* a register of [check] is not what Android's was: nothing is powered up, the chip goes back into reset */
static void
set_up_differently(void)
{
	phone();
	reg16(0x20, 0x2891);
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1 + SETUP_WRITES && written(0, 0x00, 0x0011) && never_powered(), "nothing written but [prepare]'s power-down and "
	    "[setup]: %u writes", write_count);
	CHECK(logged("expect 0x20 & 0xffff == 0x2890: read 0x2891: NOT SO"), "the log says which register differs");
	CHECK(logged("expect 0xf5 & 0xffff == 0x1a2f: read 0x1a2f"), "and reads the rest of [check] too, for the log");
	CHECK(!hakios_speaker_start(), "and it cannot be started");
	CHECK(write_count == 1 + SETUP_WRITES, "still nothing written: %u", write_count);
}

/* tfa_check=0: the old path, [check] left out (the same difference powers it up) */
static void
check_left_out(void)
{
	phone();
	boot_args = "tfa_check=0";
	reg16(0x20, 0x2891);
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size), "prepared with tfa_check=0");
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
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 0, "nothing written: %u", write_count);
}

/* another chip answers at 0x34 */
static void
wrong_chip(void)
{
	phone();
	reg16(0x03, 0x1a88);
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 0, "nothing written: %u", write_count);
}

/* the status loses its running bits while it plays: [ok] fails, reset at once */
static void
fault_while_playing(void)
{
	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size) && hakios_speaker_start(), "started");
	misread = 2;
	CHECK(hakios_speaker_healthy() && misread == 0 && !in_reset(), "one bad read is no fault (logs/093610-run.log)");
	misread = 1000;
	CHECK(!hakios_speaker_healthy() && in_reset(), "one that stays is");
	misread = 0;
	phone();
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size) && hakios_speaker_start(), "started afresh");
	reg16(0x14, 0x0080);   /* MANSTATE 0: the manager has left operating */
	CHECK(!hakios_speaker_healthy(), "the fault is seen");
	CHECK(in_reset(), "held in reset at once");
	CHECK(hakios_speaker_healthy(), "after that, held in reset: powered down, so healthy (sound.c has given up already)");
	{
		unsigned before = write_count;

		CHECK(!hakios_speaker_start() && write_count == before && in_reset(), "after a fault it is not set up and started again: %u writes",
		    write_count - before);
	}
}

/* the amplifier never reports it runs: [start]'s expect fails, reset */
static void
never_runs(void)
{
	phone();
	fault_after_start = true;
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size), "prepared");
	CHECK(!hakios_speaker_start(), "not started");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1 + SETUP_WRITES + 2, "no write after the expect that failed (0xee, 0xef not written): %u", write_count);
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
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size) && hakios_speaker_start(), "started");
	hakios_speaker_quiesce();
	CHECK(in_reset(), "held in reset on the way out");
	CHECK(write_count == 1 + SETUP_WRITES + 4, "no I2C on that path: %u writes", write_count);
}

/* another silicon revision (its low byte still 0x74, so the chip is taken for a TFA9874): [setup] stops before any write of its own */
static void
setup_other_revision(void)
{
	phone();
	reg16(0x03, 0x0a74);
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1 && written(0, 0x00, 0x0011), "nothing written but [prepare]'s power-down: %u writes", write_count);
	CHECK(logged("expect 0x03 & 0xffff == 0x0c74: read 0x0a74: NOT SO"), "the log says which revision it read");
	CHECK(logged("[setup] failed"), "and that [setup] is why");
	CHECK(!hakios_speaker_start(), "and it cannot be started");
	CHECK(write_count == 1, "still nothing written: %u", write_count);
}

/* nobody answers part-way through [setup]: at a write in the tuning, and at the key line's read; reset either way */
static void
setup_i2c_error(void)
{
	phone();
	fail_after = 30;
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 30 && never_powered(), "nothing written after the last answer, nothing powered up: %u writes", write_count);
	CHECK(logged("NOBODY ANSWERED"), "the log says so");
	CHECK(logged("[setup] failed"), "and that [setup] is why");
	CHECK(!hakios_speaker_start(), "and it cannot be started");
	hakios_speaker_stop();
	CHECK(write_count == 30, "stop writes nothing to a chip nobody answers for: %u", write_count);
}

static void
setup_i2c_error_at_key(void)
{
	phone();
	fail_after = 2;         /* [prepare]'s write and the first unhide: the key line's read is the first that nobody answers */
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "not prepared");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 2, "no write after it: %u", write_count);
	CHECK(logged("tfa9874: key: register 0xfb reads 0x0000, write 0xa0 = 0x005a: NOBODY ANSWERED") ||
	    logged("tfa9874: key: register 0xfb reads 0x0000, write 0xa0 = 0x0000"), "the key line is the one that failed: %s", log_text);
}

/* key 1 is register 0xfb xor 0x5a, written to 0xa0: a register that reads something else gives something else */
static void
key_is_computed(void)
{
	phone();
	reg16(0xfb, 0x0003);
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size), "prepared: %s", log_text);
	CHECK(written(2, 0xa0, 0x0059), "0x0003 xor 0x5a is 0x59: %04x", writes[2].value);
	CHECK(logged("key: register 0xfb reads 0x0003, write 0xa0 = 0x0059"), "the log says it");
	hakios_speaker_stop();
}

/* tfa_setup=0: [setup] left out; [check] then stops the run (the chip is in its power-on state), unless tfa_check=0 too */
static void
setup_left_out(void)
{
	phone();
	boot_args = "tfa_setup=0";
	CHECK(!hakios_speaker_prepare((const uint8_t *)script, script_size), "[check] stops it");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1, "nothing written but [prepare]'s power-down: %u writes", write_count);
	CHECK(logged("tfa_setup=0: [setup] (") && logged("left out"), "the log says so");
	CHECK(logged("expect 0x01 & 0xffff == 0x0004: read 0x0000: NOT SO"), "the check sees the chip as it was");
	phone();
	boot_args = "tfa_setup=0 tfa_check=0";
	CHECK(hakios_speaker_prepare((const uint8_t *)script, script_size), "prepared with both left out");
	CHECK(write_count == 1, "only [prepare]'s write: %u", write_count);
	hakios_speaker_stop();
	CHECK(in_reset(), "held in reset at the end");
}

/* a script with no [setup] (the one before it existed): taken as it is, [check] then decides */
static void
script_without_setup(void)
{
	static const char old[] = "[prepare]\nw 0x00 0x0011\n[check]\nexpect 0x01 0xffff 0x0004\n[start]\nw 0x00 0x0018\n[stop]\nw 0x00 0x0011\n";

	phone();
	CHECK(!hakios_speaker_prepare((const uint8_t *)old, sizeof(old) - 1), "[check] stops it: the chip was never set up");
	CHECK(logged("the script has no [setup]"), "the log says it ran none");
	CHECK(in_reset(), "held in reset");
	CHECK(write_count == 1, "nothing written but [prepare]'s power-down: %u writes", write_count);
}

/* scripts the parser refuses */
static void
scripts_refused(void)
{
	static const char write_in_check[] = "[prepare]\nw 0x00 0x0011\n[check]\nw 0x00 0x0010\n[stop]\nw 0x00 0x0011\n";
	static const char write_in_ok[] = "[prepare]\nw 0x00 0x0011\n[stop]\nw 0x00 0x0011\n[ok]\nm 0x00 0x0008 0x0008\n";
	static const char no_stop[] = "[prepare]\nw 0x00 0x0011\n[start]\nw 0x00 0x0018\n";
	static const char long_wait[] = "[prepare]\nwait 501\n[stop]\nw 0x00 0x0011\n";
	static const char key_in_check[] = "[prepare]\nw 0x00 0x0011\n[check]\nkey 0xfb 0x5a 0xa0\n[stop]\nw 0x00 0x0011\n";
	static const char set_in_ok[] = "[prepare]\nw 0x00 0x0011\n[stop]\nw 0x00 0x0011\n[ok]\nset 0x00 0x0008 0x0008\n";
	static const char setup_twice[] = "[setup]\nw 0x01 0x0004\n[setup]\nw 0x02 0x0004\n[stop]\nw 0x00 0x0011\n";
	static const char key_short[] = "[setup]\nkey 0xfb 0x5a\n[stop]\nw 0x00 0x0011\n";
	static const char setup_ok[] = "[prepare]\nw 0x00 0x0011\n[setup]\nexpect 0x03 0xffff 0x0c74\nkey 0xfb 0x5a 0xa0\n"
	    "set 0x01 0x0004 0x0004\nm 0x02 0x000f 0x0008\nw 0x0f 0x5a6b\n[stop]\nw 0x00 0x0011\n";

	phone();
	CHECK(!tfa_parse((const uint8_t *)write_in_check, sizeof(write_in_check) - 1), "a write in [check]");
	CHECK(!tfa_parse((const uint8_t *)write_in_ok, sizeof(write_in_ok) - 1), "a change in [ok]");
	CHECK(!tfa_parse((const uint8_t *)no_stop, sizeof(no_stop) - 1), "no [stop]");
	CHECK(!tfa_parse((const uint8_t *)long_wait, sizeof(long_wait) - 1), "a wait over 500 ms");
	CHECK(!tfa_parse((const uint8_t *)key_in_check, sizeof(key_in_check) - 1), "a key write in [check]");
	CHECK(!tfa_parse((const uint8_t *)set_in_ok, sizeof(set_in_ok) - 1), "a set in [ok]");
	CHECK(!tfa_parse((const uint8_t *)setup_twice, sizeof(setup_twice) - 1), "[setup] given twice");
	CHECK(!tfa_parse((const uint8_t *)key_short, sizeof(key_short) - 1), "a key line with two numbers");
	CHECK(tfa_parse((const uint8_t *)setup_ok, sizeof(setup_ok) - 1) && tfa.section[TFA_SETUP].count == 5 &&
	    tfa.ops[tfa.section[TFA_SETUP].first + 1].kind == TFA_KEY && tfa.ops[tfa.section[TFA_SETUP].first + 2].kind == TFA_M &&
	    tfa.ops[tfa.section[TFA_SETUP].first + 1].reg == 0xfb && tfa.ops[tfa.section[TFA_SETUP].first + 1].value == 0x5a &&
	    tfa.ops[tfa.section[TFA_SETUP].first + 1].mask == 0xa0, "[setup] with expect, key, set, m, w is taken");
	CHECK(!hakios_speaker_prepare((const uint8_t *)no_stop, sizeof(no_stop) - 1), "not prepared from it");
	CHECK(write_count == 0, "nothing written: %u", write_count);
	CHECK(tfa_parse((const uint8_t *)script, script_size), "the real one is taken");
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
		{ "setup_other_revision", setup_other_revision }, { "setup_i2c_error", setup_i2c_error },
		{ "setup_i2c_error_at_key", setup_i2c_error_at_key }, { "key_is_computed", key_is_computed },
		{ "setup_left_out", setup_left_out }, { "script_without_setup", script_without_setup },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL || !script_load()) {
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
