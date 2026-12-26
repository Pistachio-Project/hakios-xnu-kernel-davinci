/*
 * The Xiaomi Mi 9T's speaker amplifier (davinci, SM7150): one NXP TFA9874 ("smart PA", CoolFlux DSP) on I2C, included by
 * board/speaker.c, whose I2C by hand, log and public functions (sys/board/audio.h) it stands behind on a board that lists
 * "adsp-sm7150" and not "speaker-aw88261". Nothing here is touched unless boot-arg speaker_probe=N or sound=3/4 asks.
 *
 * Where it is, from the phone's live device tree (phone-live.dts: i2c@0x890000 = qupv3_se4_i2c, node tfa98xx@34,
 * compatible "nxp,tfa98xx") and its pin states (qupv3_se4_i2c_active: gpio53 and gpio54, function qup04; smartpa_enable_*:
 * gpio12, plain, output low while running; smartpa_int_*: gpio56, input with pull-up, "smartpa_irq"); its Android log
 * says "TFA9874 detected" at address 0x34 of bus 3 and "loaded tfa98xx.cnt - size: 510, 1 ndev, 1 nprof, profile
 * speaker, 48000". The audio the DSP gives it is the SoC's primary MI2S (board/sound.c: AFE port 0x1000, pins gpio49 bit
 * clock, 50 frame sync, 51 data out, 52 data in; davinci-audio-overlay.dtsi: qcom,msm-mi2s-master, dai_mi2s0 rx-lines 1).
 *
 * What the driver does and does not know. It knows the wiring (above), that the chip's revision register is 0x03 and its
 * low byte 0x74 for a TFA9874 (NXP's tfa98xx driver: "TFA9874 detected"), that its registers are 16 bits, the high byte
 * first, behind an 8-bit address (the same transaction as the Awinic's), and that its reset pin is active high (NXP's
 * tfa98xx_ext_reset drives it 1, then 0; Android leaves it low). It does NOT know the register map: the sequence that
 * powers the chip up, the I2S format, the DSP's speaker model, the volume field and which status bits mean a fault are
 * NXP's, in the vendor's tfa98xx.cnt (a container: 510 bytes on the phone) and driver, neither of which is in this
 * tree. So none is invented here: they are read from a script, tfa9874.seq in fw/ of the image, which is written from a
 * trace of Android's own driver (i2c trace events -- events/i2c/enable in tracefs -- on bus 3 while a tone plays, or
 * the vendor driver's register debug interface). Format, one directive a line, numbers C-style, "#" starts a comment:
 *
 *   id    REG MASK VALUE            the chip answers: REG & MASK == VALUE (default: 0x03 0x00ff 0x0074)
 *   vol   REG MASK SHIFT UNIT       the volume field: bits MASK of REG, a field at SHIFT, each step UNIT eighths of a dB
 *                                   of attenuation, the field's own maximum the most (muted or as quiet as it goes)
 *   [prepare] [setup] [check] [start] [stop] [ok]   the sections ([stop] is required; [check] and [ok] may only read)
 *   w REG VALUE                     write a register
 *   m REG MASK VALUE                read, change the bits of MASK to VALUE, write ("set" is the same line: set REG MASK VALUE)
 *   key REG_READ XOR REG_WRITE      read REG_READ, write REG_WRITE with it xor XOR: NXP's key 1 (read 0xfb, xor 0x5a, write 0xa0)
 *   wait MS
 *   expect REG MASK VALUE [MS]      read (again every ms for up to MS) until REG & MASK == VALUE, else a failure
 *
 * [setup] runs right after [prepare] and before [check], with the chip still powered down: the set-up the vendor's driver
 * gives the chip on its first start after a reset, which no trace of Android playing could show (the trace was taken
 * long after the phone's boot, with the chip already set up: it saw only the warm starts). It is the sequence of NXP's
 * driver for a TFA2-family chip without a DSP program (tfa_dsp.c tfaRunStartup(): tfa98xx_init -> the chip-specific
 * tfa9874_specific(), the container's device list, its profile's register lines, then MANSCONF "I2C configured" last
 * before PWDN is cleared -- which is [start]'s first write), from the reference kernel's sources and the phone's own
 * tfa98xx.cnt. It begins with "expect 0x03 0xffff 0x0c74": the tuning is for that one silicon revision, and on another
 * the script stops there, before any write (the reset pin goes high: [setup] is not run on a chip nobody has looked up
 * the tuning of). Every line is logged as the others are, and an I2C error stops it with the chip put into reset. Boot-arg
 * tfa_setup=0 leaves [setup] out (the chip then stays in its power-on state, which [check] refuses unless it is left out as well).
 *
 * [check] runs right after [setup], before anything is powered up, and holds only "expect" lines (the parser refuses a
 * write there): the registers Android read just before it powered the amplifier up, with the values they had then
 * (tools/tfa-trace2seq.py takes them from the trace: 0x01 = 0x0004, 0x20..0x22 = 0x2890 0xc1f1 0x047c, 0xf0, 0xf5). Our
 * kernel boots without Android's driver ever running, so the chip is in its power-on state after our reset, and the
 * set-up writes ([setup]: the audio format, which slot is the speaker's, the tuning) were not in the trace. After [setup]
 * the chip must read as Android's did; if any of those registers differs, the chip would be powered up with a format
 * nobody has checked: an I2S read one bit late turns a -50 dBFS sample into nearly full-scale noise. So a difference is a
 * failure: the reset pin goes high and the log says which register read what. Boot-arg tfa_check=0 skips [check] (the old
 * path, for a run that has decided the difference is harmless).
 *
 * [prepare] runs after a reset, with the chip powered down and its output muted; [start] only while the I2S clock runs
 * (it powers the amplifier up) and must leave the volume field alone; [stop] powers it down (run on any failure, best
 * effort); [ok] is read as often as the sound's watch asks, and every "expect" in it must hold (the fault bits). The
 * volume is set only through "vol": the field is at its maximum (the quietest) before [start] runs and again whenever
 * anything fails, and it is faded down to at most as loud as TFA_MIN_BELOW says -- 18 dB under the field's zero -- whatever
 * sound_below or Darwin's own volume ask: the DSP's speaker protection here runs from the container's speaker model,
 * which this driver does not load, so the amplifier's loudness is limited by that fixed floor and the guard (board/guard.c).
 *
 * The hard stop is the reset pin: on any failure, at the end and on a panic's way out it is driven high (the chip held in
 * reset: no output), which needs no I2C.
 */
#ifndef HAKIOS_TFA9874_H
#define HAKIOS_TFA9874_H

#define TFA_ADDRESS             0x34
#define TFA_SDA                 53
#define TFA_SCL                 54
#define TFA_RESET               12
#define TFA_IRQ                 56
#define TFA_REVISION            0x03
#define TFA_MIN_BELOW           HAKIOS_TFA_LEAST_BELOW  /* never louder than 18 dB under the volume field's zero */
#define TFA_MAX_OPS             256
#define TFA_FADE_STEP           48              /* eighths of a dB a fade step (6 dB), as the Awinic's */

enum tfa_kind { TFA_W, TFA_M, TFA_WAIT, TFA_EXPECT, TFA_KEY };
enum tfa_section { TFA_NONE, TFA_PREPARE, TFA_START, TFA_STOP, TFA_OK, TFA_CHECK, TFA_SETUP, TFA_SECTIONS };

/* (a "key" op: reg is the register read, value what it is xor-ed with, mask the register the result is written to) */
struct tfa_op {
	uint8_t kind, reg;
	uint16_t mask, value, ms;
};

static struct {
	struct tfa_op ops[TFA_MAX_OPS];
	unsigned count;
	struct { unsigned first, count; bool seen; } section[TFA_SECTIONS];
	uint8_t id_reg;
	uint16_t id_mask, id_value;
	bool have_vol;
	uint8_t vol_reg, vol_shift;
	uint16_t vol_mask, vol_unit;
	uint32_t field;                 /* the volume field now */
	uint32_t re25;                  /* the coil at 25 C in mohm, from the chip's own memory; 0: not calibrated */
	volatile uint32_t soft_below;   /* with no volume field in the script: eighths of a dB the sound is attenuated in software (sound.c) */
	bool loaded, prepared, started, reset_released;
	bool restartable;               /* set up once without fault: a start after a stop may set it up again (tfa_bring_up()) */
} tfa = { .id_reg = TFA_REVISION, .id_mask = 0x00ff, .id_value = 0x0074, .soft_below = 240 };

/* For board/sound.c: how far under full scale its samples are put before they go to the DSP (the amplifier has no volume of ours). */
uint32_t hakios_tfa_soft_below(void);   /* (a prototype before the definition, for -Wmissing-prototypes; sound.c declares it too) */
uint32_t
hakios_tfa_soft_below(void)
{
	return tfa.soft_below;
}

/* For board/tfadsp.h: the speaker's resistance at 25 C, in mohm, as the factory measured it (0: not known). */
uint32_t hakios_tfa_re25(void);
uint32_t
hakios_tfa_re25(void)
{
	return tfa.re25;
}

static bool
tfa_board(void)
{
	return hakios_board_has(HAKIOS_HAS_ADSP_SM7150) && !hakios_board_has(HAKIOS_HAS_SPEAKER_AW88261) &&
	       hakios_board()->pins.tlmm != 0;
}

static void
tfa_map(void)
{
	if (tlmm == 0) {
		tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	}
	i2c_bus.sda = TFA_SDA;
	i2c_bus.scl = TFA_SCL;
}

/* The reset pin: high holds the chip in reset (no output), low lets it run. No I2C. */
static void
tfa_reset(bool asserted)
{
	if (tlmm == 0) {
		return;
	}
	gpio_set(TFA_RESET, asserted);
	gpio_configure(TFA_RESET, 0, PULL_DOWN, 2, true);
	gpio_set(TFA_RESET, asserted);
	tfa.reset_released = !asserted;
}

/*
 * A transfer nobody answered is tried again: one write NACKed while the chip was set up again after a pause left the speaker
 * given up for the rest of the run (logs/002940-run.log), and Linux's tfa98xx driver retries its transfers likewise.
 */
#define TFA_I2C_TRIES 5

static bool
tfa_get(uint8_t reg, uint16_t *value)
{
	for (unsigned tries = 1; !register_read(TFA_ADDRESS, reg, value); tries++) {
		if (tries == TFA_I2C_TRIES) {
			return false;
		}
		wait_ms(1);
	}
	return true;
}

static bool
tfa_put(uint8_t reg, uint16_t value)
{
	for (unsigned tries = 1; !register_write(TFA_ADDRESS, reg, value); tries++) {
		if (tries == TFA_I2C_TRIES) {
			return false;
		}
		wait_ms(1);
	}
	return true;
}

/* ---- the script ---------------------------------------------------------------------------------------- */

static unsigned
tfa_words(char *line, char **word, unsigned max)
{
	unsigned n = 0;

	for (char *p = line; *p != '\0' && n < max;) {
		while (*p == ' ' || *p == '\t' || *p == '\r') {
			p++;
		}
		if (*p == '\0' || *p == '#') {
			break;
		}
		word[n++] = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#') {
			p++;
		}
		if (*p == '#') {
			*p = '\0';
			break;
		}
		if (*p != '\0') {
			*p++ = '\0';
		}
	}
	return n;
}

static unsigned long
tfa_number(const char *word)
{
	return strtoul(word, NULL, 0);
}

static bool
tfa_parse(const uint8_t *data, uint64_t size)
{
	enum tfa_section now = TFA_NONE;
	unsigned lineno = 0;
	char line[96];
	uint64_t at = 0;

	bzero(tfa.section, sizeof(tfa.section));
	tfa.count = 0;
	tfa.have_vol = false;
	tfa.id_reg = TFA_REVISION;
	tfa.id_mask = 0x00ff;
	tfa.id_value = 0x0074;
	while (at < size) {
		char *w[6];
		unsigned n, length = 0;

		while (at < size && data[at] != '\n') {
			if (length < sizeof(line) - 1) {
				line[length++] = (char)data[at];
			}
			at++;
		}
		at++;
		line[length] = '\0';
		lineno++;
		n = tfa_words(line, w, 6);
		if (n == 0) {
			continue;
		}
		if (w[0][0] == '[') {
			static const char *const names[TFA_SECTIONS] = { "", "[prepare]", "[start]", "[stop]", "[ok]", "[check]", "[setup]" };

			now = TFA_NONE;
			for (unsigned s = 1; s < TFA_SECTIONS; s++) {
				if (strcmp(w[0], names[s]) == 0) {
					now = (enum tfa_section)s;
				}
			}
			if (now == TFA_NONE || tfa.section[now].seen) {
				say("speaker: tfa9874.seq line %u: %s: not a section, or given twice\n", lineno, w[0]);
				return false;
			}
			tfa.section[now].seen = true;
			tfa.section[now].first = tfa.count;
			continue;
		}
		if (strcmp(w[0], "id") == 0 && n == 4) {
			tfa.id_reg = (uint8_t)tfa_number(w[1]);
			tfa.id_mask = (uint16_t)tfa_number(w[2]);
			tfa.id_value = (uint16_t)tfa_number(w[3]);
			continue;
		}
		if (strcmp(w[0], "vol") == 0 && n == 5) {
			tfa.vol_reg = (uint8_t)tfa_number(w[1]);
			tfa.vol_mask = (uint16_t)tfa_number(w[2]);
			tfa.vol_shift = (uint8_t)tfa_number(w[3]);
			tfa.vol_unit = (uint16_t)tfa_number(w[4]);
			if (tfa.vol_mask == 0 || tfa.vol_shift > 15 || tfa.vol_unit == 0) {
				say("speaker: tfa9874.seq line %u: a volume field needs a mask, a shift to 15 and a step\n", lineno);
				return false;
			}
			tfa.have_vol = true;
			continue;
		}
		if (now == TFA_NONE || tfa.count >= TFA_MAX_OPS) {
			say("speaker: tfa9874.seq line %u: %s: outside a section, or too many lines\n", lineno, w[0]);
			return false;
		}
		struct tfa_op *op = &tfa.ops[tfa.count];

		bzero(op, sizeof(*op));
		if (strcmp(w[0], "w") == 0 && n == 3) {
			op->kind = TFA_W;
			op->reg = (uint8_t)tfa_number(w[1]);
			op->value = (uint16_t)tfa_number(w[2]);
		} else if ((strcmp(w[0], "m") == 0 || strcmp(w[0], "set") == 0) && n == 4) {
			op->kind = TFA_M;
			op->reg = (uint8_t)tfa_number(w[1]);
			op->mask = (uint16_t)tfa_number(w[2]);
			op->value = (uint16_t)tfa_number(w[3]);
		} else if (strcmp(w[0], "key") == 0 && n == 4) {
			op->kind = TFA_KEY;
			op->reg = (uint8_t)tfa_number(w[1]);
			op->value = (uint16_t)tfa_number(w[2]);
			op->mask = (uint8_t)tfa_number(w[3]);
		} else if (strcmp(w[0], "wait") == 0 && n == 2) {
			op->kind = TFA_WAIT;
			op->ms = (uint16_t)tfa_number(w[1]);
		} else if (strcmp(w[0], "expect") == 0 && (n == 4 || n == 5)) {
			op->kind = TFA_EXPECT;
			op->reg = (uint8_t)tfa_number(w[1]);
			op->mask = (uint16_t)tfa_number(w[2]);
			op->value = (uint16_t)tfa_number(w[3]);
			op->ms = n == 5 ? (uint16_t)tfa_number(w[4]) : 0;
		} else {
			say("speaker: tfa9874.seq line %u: %s: not understood\n", lineno, w[0]);
			return false;
		}
		if ((now == TFA_CHECK || now == TFA_OK) && (op->kind == TFA_W || op->kind == TFA_M || op->kind == TFA_KEY)) {
			/* (these two are reads only: [check] decides whether anything may be written, [ok] is run while it plays) */
			say("speaker: tfa9874.seq line %u: a write in [check] or [ok], which may only read\n", lineno);
			return false;
		}
		if (op->kind == TFA_WAIT && op->ms > 500) {
			say("speaker: tfa9874.seq line %u: a wait of more than 500 ms\n", lineno);
			return false;
		}
		tfa.count++;
		tfa.section[now].count = tfa.count - tfa.section[now].first;
	}
	if (!tfa.section[TFA_STOP].seen || tfa.section[TFA_STOP].count == 0) {
		say("speaker: tfa9874.seq has no [stop] section: the amplifier is not started without a way to stop it\n");
		return false;
	}
	say("speaker: tfa9874.seq: %u lines (prepare %u, setup %u, check %u, start %u, stop %u, ok %u), volume field %s\n", tfa.count,
	    tfa.section[TFA_PREPARE].count, tfa.section[TFA_SETUP].count, tfa.section[TFA_CHECK].count, tfa.section[TFA_START].count, tfa.section[TFA_STOP].count,
	    tfa.section[TFA_OK].count,
	    tfa.have_vol ? "given" : "NOT GIVEN (the amplifier then runs at the level the script leaves)");
	return true;
}

/* One section, each line said; false at the first that fails unless `all'. */
static bool
tfa_run(enum tfa_section s, bool all)
{
	bool ok = true;

	for (unsigned i = 0; i < tfa.section[s].count; i++) {
		const struct tfa_op *op = &tfa.ops[tfa.section[s].first + i];
		uint16_t value = 0;
		bool good = true;

		switch (op->kind) {
		case TFA_W:
			good = tfa_put(op->reg, op->value);
			say("speaker: tfa9874: write 0x%02x = 0x%04x%s\n", op->reg, op->value, good ? "" : ": NOBODY ANSWERED");
			break;
		case TFA_M:
			good = tfa_get(op->reg, &value) && tfa_put(op->reg, (uint16_t)((value & ~op->mask) | (op->value & op->mask)));
			say("speaker: tfa9874: change 0x%02x (was 0x%04x) bits 0x%04x to 0x%04x%s\n", op->reg, value, op->mask, op->value,
			    good ? "" : ": NOBODY ANSWERED");
			break;
		case TFA_KEY:
			good = tfa_get(op->reg, &value) && tfa_put((uint8_t)op->mask, (uint16_t)(value ^ op->value));
			say("speaker: tfa9874: key: register 0x%02x reads 0x%04x, write 0x%02x = 0x%04x%s\n", op->reg, value, (uint8_t)op->mask,
			    (uint16_t)(value ^ op->value), good ? "" : ": NOBODY ANSWERED");
			break;
		case TFA_WAIT:
			wait_ms(op->ms);
			break;
		case TFA_EXPECT:
			for (unsigned t = 0;; t++) {
				good = tfa_get(op->reg, &value) && (value & op->mask) == op->value;
				if (good || t >= op->ms) {
					break;
				}
				wait_ms(1);
			}
			say("speaker: tfa9874: expect 0x%02x & 0x%04x == 0x%04x: read 0x%04x%s\n", op->reg, op->mask, op->value, value,
			    good ? "" : ": NOT SO");
			break;
		}
		if (!good) {
			ok = false;
			if (!all) {
				return false;
			}
		}
	}
	return ok;
}

/* The volume field written (no more than its mask holds). */
static bool
tfa_field_write(uint32_t field)
{
	uint16_t value;
	uint32_t most = (uint32_t)tfa.vol_mask >> tfa.vol_shift;

	if (!tfa.have_vol) {
		return true;
	}
	if (field > most) {
		field = most;
	}
	if (!tfa_get(tfa.vol_reg, &value)) {
		return false;
	}
	value = (uint16_t)((value & ~tfa.vol_mask) | ((field << tfa.vol_shift) & tfa.vol_mask));
	tfa.field = field;
	return tfa_put(tfa.vol_reg, value);
}

/* Everything off at once: the reset pin first (no I2C needed), then, if it can be reached, the script's [stop] (a log). */
static void
tfa_down(const char *why)
{
	say("speaker: tfa9874 powered down: %s\n", why);
	tfa_reset(true);
	tfa.started = false;
	tfa.prepared = false;
}

static bool tfa_bring_up(void);

static bool
tfa_prepare(const uint8_t *script, uint64_t size)
{
	tfa_map();
	if (script == NULL || !tfa_parse(script, size)) {
		say("speaker: no usable tfa9874.seq: put it into firmware/davinci/fw/ (how to write it: the notes of the audio port)\n");
		return false;
	}
	tfa.loaded = true;
	return tfa_bring_up();
}

/*
 * Out of reset, the chip checked, [prepare], [setup] and [check] run: prepared, powered down. Once from tfa_prepare(), and again
 * from tfa_start() after every stop -- tfa_down() holds the chip in reset, which undoes all of it (logs/212010-run.log: the second
 * sound after three seconds of silence found it "not prepared", and the amplifiers were given up on). The script stays parsed.
 */
static bool
tfa_bring_up(void)
{
	uint16_t id = 0;

	tfa.restartable = false;        /* (until this succeeds: a chip that failed [setup] or [check] is not written to again) */
	say("speaker: the TFA9874 at I2C address %#x of the bus gpio%u/gpio%u: reset pin gpio%u released (it is active high)\n",
	    TFA_ADDRESS, TFA_SDA, TFA_SCL, TFA_RESET);
	tfa_reset(true);
	wait_ms(2);
	tfa_reset(false);
	wait_ms(10);
	if (!tfa_get(tfa.id_reg, &id)) {
		tfa_down("nobody at 0x34");
		return false;
	}
	say("speaker: the TFA9874's register 0x%02x reads 0x%04x%s\n", tfa.id_reg, id,
	    (id & tfa.id_mask) == tfa.id_value ? ": a TFA9874" : ": NOT A TFA9874 (wrong chip or wrong wiring)");
	if ((id & tfa.id_mask) != tfa.id_value) {
		tfa_down("it is not the chip that was expected");
		return false;
	}
	if (!tfa_field_write((uint32_t)tfa.vol_mask >> tfa.vol_shift) || !tfa_run(TFA_PREPARE, false) ||
	    !tfa_field_write((uint32_t)tfa.vol_mask >> tfa.vol_shift)) {
		tfa_down("[prepare] failed");
		return false;
	}
	{
		uint32_t setup = 1;

		PE_parse_boot_argn("tfa_setup", &setup, sizeof(setup));
		if (setup == 0) {
			say("speaker: tfa_setup=0: [setup] (%u lines) left out: the chip stays as the reset left it\n",
			    tfa.section[TFA_SETUP].count);
		} else if (tfa.section[TFA_SETUP].count == 0) {
			say("speaker: the script has no [setup]: the chip stays as the reset left it\n");
		} else if (!tfa_run(TFA_SETUP, false)) {
			/* (stopped at the first line that failed: an I2C error, or the revision not the one the tuning is for) */
			tfa_down("[setup] failed: the chip is not set up, or is not the revision the set-up is for");
			return false;
		} else {
			say("speaker: [setup] done (%u lines): the chip is configured, still powered down\n", tfa.section[TFA_SETUP].count);
		}
	}
	{
		uint32_t check = 1;

		PE_parse_boot_argn("tfa_check", &check, sizeof(check));
		if (check == 0) {
			say("speaker: tfa_check=0: [check] (%u reads) left out\n", tfa.section[TFA_CHECK].count);
		} else if (tfa.section[TFA_CHECK].count == 0) {
			/*
			 * A script with no [check] at all is one written before the section existed (the image tree's copy of
			 * tfa9874.seq was such a one on 2026-12-12): with tfa_check on it must not pass as checked, or the amplifier
			 * would be powered up unverified, the very case [check] is there to stop. tfa_check=0 still runs it.
			 */
			tfa_down("[check]: the script has no [check] section (an old tfa9874.seq: copy the new one into fw/, or tfa_check=0)");
			return false;
		} else if (!tfa_run(TFA_CHECK, true)) {
			/* (all of it read, for the log to show every register that differs; nothing was powered up) */
			tfa_down("[check]: the chip is not set up as Android's was when it powered the amplifier up");
			return false;
		}
	}
	{
		uint16_t mtp = 0, re = 0;

		/* (0xf0 bit 1, MTPEX: the calibration was done; 0xf5, R25C: tfa98xx.c) */
		tfa.re25 = tfa_get(0xf0, &mtp) && (mtp & 2) && tfa_get(0xf5, &re) ? re : 0;
	}
	tfa.prepared = true;
	tfa.restartable = true;
	say("speaker: the TFA9874 is prepared, powered down, the volume at its quietest\n");
	return true;
}

static bool
tfa_start(void)
{
	if (!tfa.prepared && tfa.loaded && tfa.restartable) {
		say("speaker: the TFA9874 was stopped (held in reset since): set up again\n");
		if (!tfa_bring_up()) {
			return false;
		}
	}
	if (!tfa.prepared) {
		say("speaker: the TFA9874 is not prepared\n");
		return false;
	}
	if (!tfa_field_write((uint32_t)tfa.vol_mask >> tfa.vol_shift) || !tfa_run(TFA_START, false)) {
		tfa.restartable = false;        /* (a fault: not set up again by the next start) */
		tfa_down("[start] failed");
		return false;
	}
	tfa.started = true;
	say("speaker: the TFA9874 is powered up, at its quietest\n");
	return true;
}

static bool
tfa_volume(uint32_t below, uint32_t step_ms)
{
	uint32_t target, most = (uint32_t)tfa.vol_mask >> tfa.vol_shift;

	if (!tfa.started) {
		return false;
	}
	if (below < TFA_MIN_BELOW) {
		say("speaker: tfa9874: %u eighths of a dB under is louder than the floor of %u: the floor\n", below, TFA_MIN_BELOW);
		below = TFA_MIN_BELOW;
	}
	if (!tfa.have_vol) {
		tfa.soft_below = below;         /* the amplifier stays at its own level: the samples are turned down instead */
		say("speaker: the TFA9874 has no volume field in the script: the samples are turned down %u.%03u dB in software\n",
		    below / 8, below % 8 * 125);
		return true;
	}
	target = below / tfa.vol_unit;
	if (target > most) {
		target = most;
	}
	while (tfa.field != target) {
		uint32_t step = TFA_FADE_STEP / tfa.vol_unit ? TFA_FADE_STEP / tfa.vol_unit : 1;
		uint32_t next = tfa.field > target ? (tfa.field - target > step ? tfa.field - step : target) :
		    (target - tfa.field > step ? tfa.field + step : target);

		if (!tfa_field_write(next)) {
			tfa_down("the volume could not be written");
			return false;
		}
		wait_ms(step_ms);
	}
	say("speaker: the TFA9874's volume field is %u: %u.%03u dB under its zero\n", tfa.field, below / 8, below % 8 * 125);
	return true;
}

static bool
tfa_healthy(void)
{
	/*
	 * Not started: stopped (or never started), and then held in reset by its pin (tfa_down(): a GPIO, no I2C that could fail),
	 * which is as powered down as it gets. board/sound.c asks this right after each stop, and an answer of false there gives
	 * the amplifiers up for the rest of the run (logs/211228-run.log: Darwin's tone played, then three seconds of silence
	 * stopped the amplifier, and nothing was heard again).
	 */
	if (!tfa.started) {
		return true;
	}
	for (unsigned tries = 1; tfa.section[TFA_OK].count != 0 && !tfa_run(TFA_OK, false); tries++) {
		uint16_t r[6] = { 0 };

		/*
		 * Once in 792 looks the control register read 0 with nothing else wrong (logs/093610-run.log), which muted the rest of
		 * the run: read again at once, twice, and only what stays is a fault. What the chip says of itself, for the log:
		 * 0x10 (alarms, cleared by the read), 0x11 (clocks, amplifier), 0x13, 0x14 (its state), 0x15 (battery).
		 */
		for (unsigned i = 0; i < 6; i++) {
			(void)tfa_get((const uint8_t[]){ 0x00, 0x10, 0x11, 0x13, 0x14, 0x15 }[i], &r[i]);
		}
		say("speaker: tfa9874: [ok] did not hold, look %u of 3: 0x00 %04x 0x10 %04x 0x11 %04x 0x13 %04x 0x14 %04x 0x15 %04x\n", tries,
		    r[0], r[1], r[2], r[3], r[4], r[5]);
		if (tries < 3) {
			wait_ms(1);
			continue;
		}
		tfa.restartable = false;        /* (a fault: not set up again by the next start) */
		tfa_down("[ok] did not hold: a fault");
		return false;
	}
	return true;
}

static void
tfa_stop(void)
{
	if (!tfa.prepared && !tfa.started) {
		tfa_map();              /* (sound=2 comes here with the chip never touched) */
		tfa_reset(true);
		return;
	}
	(void)tfa_field_write((uint32_t)tfa.vol_mask >> tfa.vol_shift);
	(void)tfa_run(TFA_STOP, true);
	tfa_down("stopped");
}

static void
tfa_quiesce(void)
{
	/*
	 * (reset_released too: a panic while [prepare] or [check] runs comes after the pin was let go and before `prepared'
	 * is set; the reset pin is the one thing that needs no I2C, so it is driven whenever it was ever released)
	 */
	if (tfa.prepared || tfa.started || tfa.reset_released) {
		tfa_down("the kernel is on its way out");     /* the reset pin only: no I2C on this path */
	}
}

/* speaker_probe=N: nothing is switched on, the chip is asked who it is (level 2). */
static void
tfa_probe(unsigned level)
{
	uint16_t value = 0;

	tfa_map();
	say("speaker: a look at the Mi 9T's TFA9874 (level %u; nothing is switched on)\n", level);
	show_pin(TFA_RESET, "the amplifier's reset: Android has it output low while running, high holds it in reset");
	show_pin(TFA_SDA, "I2C data");
	show_pin(TFA_SCL, "I2C clock");
	show_pin(TFA_IRQ, "the amplifier's interrupt");
	for (unsigned pin = 49; pin <= 52; pin++) {
		show_pin(pin, "primary MI2S");
	}
	if (level >= 2) {
		if (tfa_get(TFA_REVISION, &value)) {
			say("speaker: the TFA9874's register 0x03 = 0x%04x: %s\n", value,
			    (value & 0xff) == 0x74 ? "a TFA9874" : "not what a TFA9874 reads (0x..74)");
			if (tfa_get(0x00, &value)) {
				say("speaker: its register 0x00 (status flags) = 0x%04x\n", value);
			}
		} else {
			say("speaker: nobody at 0x%02x (in reset or unpowered: its reset pin is not touched at this level)\n", TFA_ADDRESS);
		}
	}
	say("speaker: done\n");
}

#endif /* HAKIOS_TFA9874_H */
