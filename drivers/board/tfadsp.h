/*
 * NXP's speaker protection for the Mi 9T's TFA9874, which runs on the audio DSP: included by board/sound.c. The DSP's firmware
 * has it as two AFE modules: 0x1000B911 in the speaker's port (0x1000), and 0x1000B912 in the port the amplifier's measured
 * current and voltage come in by (0x1001, data line 1), from which the first knows the coil's resistance and temperature.
 * Android runs it whenever the speaker plays; what is sent here is what it sends, in its order (techpack/audio: q6afe.c
 * __afe_port_start(), tfa98xx.c tfa98xx_adsp_send_calib_values(); the feedback port is started before the speaker's, seen in
 * the phone's log), with the topologies and the tuning of fw/tfadsp.bin (tools/tfadsp-extract.py, from the phone's own files).
 *
 *   tfadsp=1   (the default for sound=4) set it up and look at it while sound plays; 2: every answer is logged, as for sound=2 and 3. THE LEVEL STAYS AS IT IS without it: with
 *              no feedback the module passes sound on UNPROTECTED and says nothing, so an accepted command proves nothing.
 *              (0, the default for sound=2 and 3: none of it is sent.) The test signal of sound=2 and sound=3 is then noise, for up to 20 s: a tone
 *              is too narrow for the module to measure by.
 *   tfadsp_below=N   with it, eighths of a dB under full scale (72 to 144, no louder; default 96): how loud the speaker may be
 *              WHILE its coil is being measured. It starts at HAKIOS_TFA_LEAST_BELOW, and goes back there when loud sound has
 *              played for TFADSP_BLIND_MS without a new measurement, or the coil is at TFADSP_HOT. The guard reckons with N.
 *   tfadsp_fault=N   for a test, after 3 s (of the louder level, if one is asked for): 1 the feedback port is stopped, 2 the
 *              module is told to pass sound on
 */
#ifndef HAKIOS_TFADSP_H
#define HAKIOS_TFADSP_H

#define AFE_PORT_CMD_GET_PARAM_V2               0x000100f0u
#define AFE_PORT_CMDRSP_GET_PARAM_V2            0x00010106u
#define AFE_CMD_ADD_TOPOLOGIES                  0x000100f8u
#define AFE_CMD_SHARED_MEM_MAP_REGIONS          0x000100eau
#define AFE_CMDRSP_SHARED_MEM_MAP_REGIONS       0x000100ebu
#define AFE_CMD_SHARED_MEM_UNMAP_REGIONS        0x000100ecu
#define AFE_PARAM_ID_SET_TOPOLOGY               0x0001025au
#define AFE_MODULE_FEEDBACK                     0x00010257u
#define AFE_PARAM_ID_FEEDBACK_PATH_CFG          0x0001022cu

#define TFADSP_FEEDBACK_PORT    0x1001u         /* AFE_PORT_ID_PRIMARY_MI2S_TX */
#define TFADSP_RX               0x1000b911u
#define TFADSP_TX               0x1000b912u
#define TFADSP_RX_TOPOLOGY      0x1000b910u
#define TFADSP_TX_TOPOLOGY      0x1000b909u
#define TFADSP_ENABLE           0x1000b920u     /* of both modules */
#define TFADSP_COMMAND          0x1000b921u     /* one message of NXP's, done when the module next processes sound */
#define TFADSP_RESULT           0x1000b922u     /* the last message's answer: 24-bit words, the high byte first */
#define TFADSP_BYPASS           0x1000b923u
#define TFADSP_MESSAGE          32              /* what Android sends of each (union afe_spkr_prot_config) */

/* fw/tfadsp.bin, and where its two parts and the DSP's answers are in the page shown to the DSP */
#define TFADSP_TOPOLOGIES_BYTES 788
#define TFADSP_TUNING_BYTES     2308
#define TFADSP_TUNING_AT        1024
#define TFADSP_ANSWER_AT        3584
#define TFADSP_UNTOUCHED        0xa5            /* the answer's place before it is asked for: a DSP that writes nothing is seen */
_Static_assert(TFADSP_TOPOLOGIES_BYTES <= TFADSP_TUNING_AT && TFADSP_TUNING_AT + TFADSP_TUNING_BYTES <= TFADSP_ANSWER_AT &&
    TFADSP_ANSWER_AT + 256 <= TFADSP_BYTES, "the three do not overlap in the page");

extern uint32_t hakios_tfa_re25(void);          /* board/speaker.c (tfa9874.h) */

static struct {
	uint32_t wanted;                /* boot-arg tfadsp */
	bool mapped, known, on, feedback_on;    /* known: the DSP has the topologies */
	uint32_t handle;
	unsigned turn;                  /* of tfadsp_look() */
	uint32_t looks, alive, measured;
	uint32_t fault;                 /* boot-arg tfadsp_fault */
	int32_t celsius;                /* the last answer's, in 1/16384 */
	uint32_t status;
	uint32_t louder;                /* eighths of a dB over HAKIOS_TFA_LEAST_BELOW that a measured coil allows (boot-arg tfadsp_below) */
	uint32_t lift;                  /* of those, what the samples have now: the feeder's */
	volatile bool trusted;          /* the coil is being measured: the lift may be there */
	volatile uint32_t blind_ms;     /* loud sound sent since the last measurement */
	uint32_t streak, fell;          /* measurements in a row; times the trust was lost */
	uint32_t repairs;               /* tfadsp_repair() since the coil was last trusted */
	bool calibrated;                /* the module has this speaker's own resistance (the tuning's 7.4 ohm would read 26 C too cool) */
	uint64_t last_look, trusted_since;
} tfadsp;

#define TFADSP_LOOK_US          50000           /* one answer of three: a temperature every 150 ms */
#define TFADSP_LOUD             40000           /* a period's mean square, -44 dBFS as sent: noise at -38 is always measured by */
/*
 * A coil that has settled gives the same temperature for up to 3 s of loud music (logs/094900-run.log): 10 s. The guard alone holds
 * the power meanwhile, at any level: 0.5, 0.25 and 0.1 W over 0.2, 3 and 60 s (10 V, 6.7 ohm), for a speaker of 0.5 W (no rating of the
 * Mi 9T's 0.9 cc one is published; other makers' 11 x 15 mm ones are rated 0.5 to 0.7 W in 1 cc, 0.8 to 1 W at most).
 */
#define TFADSP_BLIND_MS         10000
#define TFADSP_HOT              60              /* C */
#define TFADSP_COOL             50              /* C: no louder again before it */
#define TFADSP_STREAK           3
#define TFADSP_STREAK_AGAIN     20              /* after a fall: 3 s, not to go up and down with the music */

static int32_t
tfadsp_word(const uint8_t *b)
{
	return (int32_t)((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8) >> 8;
}

/*
 * The coil's temperature (in 1/16384 C) out of the answers to 0x8B and 0x8D, and whether it is MEASURED: the module says it has a
 * signal to measure by (status bit 3, clear on Android too while a faint tone plays), the temperature is one a coil can have and
 * is not the last one again. The resistance beside it is only the calibration's, given back: it is right with no feedback at all.
 */
#define TFADSP_MEASURING        8
#define TFADSP_DEGREE           16384

static bool
tfadsp_measured(int32_t celsius, int32_t before, uint32_t status)
{
	return (status & TFADSP_MEASURING) != 0 && celsius > 0 && celsius < 80 * TFADSP_DEGREE && celsius != before;
}

static void
tfadsp_distrust(const char *why)
{
	if (tfadsp.trusted) {
		tfadsp.fell++;
		say("sound: tfadsp: BACK TO 18 dB: %s (coil %d C, %u ms of loud sound unmeasured)\n", why, tfadsp.celsius / TFADSP_DEGREE,
		    tfadsp.blind_ms);
	}
	tfadsp.trusted = false;
	tfadsp.streak = 0;
}

/* What a reading of the temperature means for the level. */
static void
tfadsp_judge(int32_t celsius, bool measured)
{
	if (celsius >= TFADSP_HOT * TFADSP_DEGREE) {
		tfadsp_distrust("the coil is hot");
		return;
	}
	if (!measured) {
		return;                 /* (silence, or no feedback: blind_ms tells them apart) */
	}
	tfadsp.blind_ms = 0;
	tfadsp.streak = celsius < TFADSP_COOL * TFADSP_DEGREE ? tfadsp.streak + 1 : 0;
	if (!tfadsp.trusted && tfadsp.louder != 0 && tfadsp.calibrated && tfadsp.streak >= (tfadsp.fell != 0 ? TFADSP_STREAK_AGAIN : TFADSP_STREAK)) {
		tfadsp.trusted_since = now_us();
		tfadsp.repairs = 0;
		tfadsp.trusted = true;
		say("sound: tfadsp: the coil is measured: LOUDER, %u eighths of a dB under full scale\n", HAKIOS_TFA_LEAST_BELOW - tfadsp.louder);
	}
}

/*
 * The lift of the next period, moved 1 dB up or 3 dB down at a time. Decided here, on the feeder's side, from blind_ms alone: a
 * watcher that waits for a DSP that does not answer cannot hold the level up.
 */
static uint32_t
tfadsp_lift(void)
{
	uint32_t target = tfadsp.on && tfadsp.trusted && tfadsp.blind_ms < TFADSP_BLIND_MS ? tfadsp.louder : 0;

	if (tfadsp.lift < target) {
		tfadsp.lift = target - tfadsp.lift > 8 ? tfadsp.lift + 8 : target;
	} else if (tfadsp.lift > target) {
		tfadsp.lift = tfadsp.lift - target > 24 ? tfadsp.lift - 24 : target;
	}
	return tfadsp.lift;
}

/* A period as it goes to the DSP: loud ones count until the next measurement. */
static void
tfadsp_sent(const int16_t *samples, uint32_t count)
{
	uint64_t sum = 0;

	for (uint32_t i = 0; i < 2 * count; i++) {
		sum += (uint64_t)((int64_t)samples[i] * samples[i]);
	}
	if (sum / (2 * count) >= TFADSP_LOUD && tfadsp.blind_ms < TFADSP_BLIND_MS) {
		tfadsp.blind_ms += count / 48;
	}
}

static uint8_t *
tfadsp_page(void)
{
	return (uint8_t *)(buffer + TFADSP_AT);
}

static uint64_t
tfadsp_address(uint32_t at)
{
	return buffer_address + TFADSP_AT + at;
}

/* A parameter of a module, as the DSP has it, in *data (up to 192 bytes; TFADSP_UNTOUCHED where it wrote nothing). */
static bool
tfadsp_get(const char *what, uint16_t port, uint32_t module, uint32_t param, uint8_t *data, uint16_t size)
{
	uint8_t *place = tfadsp_page() + TFADSP_ANSWER_AT;
	struct {
		uint16_t port, size;
		uint32_t low, high, handle, module, param;
		struct afe_param head;
	} __attribute__((packed)) ask = {
		port, (uint16_t)(sizeof(struct afe_param) + size), (uint32_t)tfadsp_address(TFADSP_ANSWER_AT),
		(uint32_t)(tfadsp_address(TFADSP_ANSWER_AT) >> 32), tfadsp.handle, module, param, { module, param, size, 0 },
	};
	struct hakios_apr_answer answer;

	if (size > 192) {
		return false;
	}
	memset(place, TFADSP_UNTOUCHED, 256);
	memcpy(place, &ask.head, sizeof(ask.head));
	hakios_cache_flush((uintptr_t)place, (uintptr_t)place + 256);
	if (!command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_GET_PARAM_V2, &ask, sizeof(ask), AFE_PORT_CMDRSP_GET_PARAM_V2, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: %s: REFUSED: %s\n", what, hakios_apr_status_name(answer.words[0]));
		return false;
	}
	hakios_cache_invalidate((uintptr_t)place, (uintptr_t)place + 256);
	memcpy(data, place + sizeof(ask.head), size);
	return true;
}

static bool
tfadsp_message(const char *what, const uint8_t *message, unsigned length)
{
	uint8_t padded[TFADSP_MESSAGE] = { 0 };

	memcpy(padded, message, length);
	return afe_port_param(what, MI2S_PORT, TFADSP_RX, TFADSP_COMMAND, padded, sizeof(padded));
}

static bool
tfadsp_topology(const char *what, uint16_t port, uint32_t topology)
{
	uint32_t set[2] = { 1, topology };

	return afe_port_param(what, port, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_SET_TOPOLOGY, set, sizeof(set));
}

/* The file in the page, the page shown to the AFE, the topologies given to it: once for each start of the DSP. */
static bool
tfadsp_load(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property, low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)tfadsp_address(0), (uint32_t)(tfadsp_address(0) >> 32), TFADSP_BYTES };
	uint32_t add[4] = { (uint32_t)tfadsp_address(0), (uint32_t)(tfadsp_address(0) >> 32), 0, TFADSP_TOPOLOGIES_BYTES };
	struct hakios_apr_answer answer;
	const uint8_t *file;
	uint64_t size = 0;

	if (tfadsp.known) {
		return true;
	}
	file = hakios_adsp_fw_file("tfadsp.bin", &size);
	if (file == NULL || size != TFADSP_TOPOLOGIES_BYTES + TFADSP_TUNING_BYTES) {
		say("sound: tfadsp: no fw/tfadsp.bin of %u bytes in the image (tools/tfadsp-extract.py): no protection\n",
		    TFADSP_TOPOLOGIES_BYTES + TFADSP_TUNING_BYTES);
		if (file != NULL) {
			hakios_adsp_fw_free(file, size);
		}
		return false;
	}
	memcpy(tfadsp_page(), file, TFADSP_TOPOLOGIES_BYTES);
	memcpy(tfadsp_page() + TFADSP_TUNING_AT, file + TFADSP_TOPOLOGIES_BYTES, TFADSP_TUNING_BYTES);
	hakios_adsp_fw_free(file, size);
	hakios_cache_flush((uintptr_t)tfadsp_page(), (uintptr_t)tfadsp_page() + TFADSP_BYTES);
	if (!tfadsp.mapped) {
		if (!command("tfadsp: our page, mapped for the AFE", APR_SVC_AFE, 0, AFE_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
		    AFE_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
			return false;
		}
		tfadsp.mapped = true;
		tfadsp.handle = answer.words[0];
	}
	add[2] = tfadsp.handle;
	tfadsp.known = command("tfadsp: the two topologies, added", APR_SVC_AFE, 0, AFE_CMD_ADD_TOPOLOGIES, add, sizeof(add), 0, NULL);
	return tfadsp.known;
}

/* The feedback port, set up from nothing (a stop takes all of it away) and started. */
static bool
tfadsp_feedback(void)
{
	uint32_t feedback[7] = { 1, MI2S_PORT, 2, 1, 2, 0, 0 }, enable = 1;
	struct afe_i2s_cfg i2s = { .version = 1, .rate = RATE, .bits = MI2S_BITS, .channel_mode = 2 /* SD1: qcom,msm-mi2s-tx-lines */,
		                   .mono_stereo = 1, .ws_source = 1 };
	uint16_t start[2] = { TFADSP_FEEDBACK_PORT, 0 };

	tfadsp.feedback_on = afe_port_param("tfadsp: the feedback goes to the speaker's port", TFADSP_FEEDBACK_PORT, AFE_MODULE_FEEDBACK,
	        AFE_PARAM_ID_FEEDBACK_PATH_CFG, feedback, sizeof(feedback)) &&
	    tfadsp_topology("tfadsp: the feedback port's topology", TFADSP_FEEDBACK_PORT, TFADSP_TX_TOPOLOGY) &&
	    afe_port_param("tfadsp: the feedback module, on", TFADSP_FEEDBACK_PORT, TFADSP_TX, TFADSP_ENABLE, &enable, sizeof(enable)) &&
	    afe_port_param("tfadsp: the feedback port: 2 channels of 24 bits at 48 kHz, data line 1", TFADSP_FEEDBACK_PORT,
	        AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s)) &&
	    command("tfadsp: the feedback port, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return tfadsp.feedback_on;
}

/* The feedback port up, and the speaker's port given its topology and tuning: the bit clock on, before the speaker's port is set up. */
static bool
tfadsp_on(void)
{
	struct {
		uint16_t port, size;
		uint32_t low, high, handle;
	} __attribute__((packed)) tuning = { MI2S_PORT, TFADSP_TUNING_BYTES, (uint32_t)tfadsp_address(TFADSP_TUNING_AT),
		                             (uint32_t)(tfadsp_address(TFADSP_TUNING_AT) >> 32), 0 };

	tfadsp.on = false;
	tfadsp.trusted = false;
	tfadsp.streak = 0;
	tfadsp.calibrated = false;
	tfadsp.turn = 0;
	if (tfadsp.wanted == 0 || !(space_users & 1u) || space.passed || !tfadsp_load()) {
		return false;
	}
	tuning.handle = tfadsp.handle;
	if (!tfadsp_feedback() || !tfadsp_topology("tfadsp: the speaker's port's topology", MI2S_PORT, TFADSP_RX_TOPOLOGY)) {
		return false;
	}
	tfadsp.on = command("tfadsp: the speaker's tuning, 17 parameters", APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, &tuning,
	    sizeof(tuning), 0, NULL);
	return tfadsp.on;
}

static void
tfadsp_off(void)
{
	uint16_t stop[2] = { TFADSP_FEEDBACK_PORT, 0 };

	if (tfadsp.feedback_on) {
		command("tfadsp: the feedback port, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		tfadsp.feedback_on = false;
	}
	tfadsp.on = false;
	tfadsp.trusted = false;
}

static void
tfadsp_start(void)
{
	for (unsigned tries = 1; tfadsp.wanted != 0 && tries <= 3 && !tfadsp_on(); tries++) {
		say("sound: tfadsp: THE PROTECTION DID NOT START, try %u of 3\n", tries);
		tfadsp_off();
	}
}

/* The page taken back from the DSP: before the SMMU's context goes. */
static void
tfadsp_unload(void)
{
	if (tfadsp.mapped) {
		command("tfadsp: our page, unmapped", APR_SVC_AFE, 0, AFE_CMD_SHARED_MEM_UNMAP_REGIONS, &tfadsp.handle, sizeof(tfadsp.handle), 0, NULL);
	}
	tfadsp.mapped = tfadsp.known = false;
}

/*
 * One look while the ports run, some periods after the last (the module does one message when it next processes sound): the
 * answer to the last look's message, then the next message, of three by turns, so that an old answer left in place is seen.
 * The list of live values (message 0x0B) that NXP's driver sends first is NEVER sent: this firmware takes its first field for a
 * number of items, not bytes, and drops the driver's (Android gets zeros from then on), and the driver's addresses, sent with a
 * right number, would have the DSP read a word at an odd address. Without a list 0x8B answers five words: the time, then two
 * values of the first and the second speaker each.
 */
static void
tfadsp_look(void)
{
	static const struct { uint8_t message[3]; const char *what; } asks[] = {
		{ { 0x00, 0x80, 0xfe }, "tfadsp: ask for the version" },
		{ { 0x00, 0x80, 0x8b }, "tfadsp: ask for the live values" },
		{ { 0x00, 0x80, 0x8d }, "tfadsp: ask for the status" },
	};
	uint8_t a[TFADSP_MESSAGE];
	unsigned turn = tfadsp.turn++;
	uint32_t re25 = hakios_tfa_re25();

	if (!tfadsp.on) {
		return;
	}
	if (turn == 0) {
		uint8_t rx[4], tx[4];

		if (tfadsp_get("tfadsp: whether the protection is on", MI2S_PORT, TFADSP_RX, TFADSP_ENABLE, rx, sizeof(rx)) &&
		    tfadsp_get("tfadsp: whether the feedback module is on", TFADSP_FEEDBACK_PORT, TFADSP_TX, TFADSP_ENABLE, tx, sizeof(tx))) {
			say("sound: tfadsp: the DSP says: protection %02x%02x%02x%02x, feedback %02x%02x%02x%02x (01000000 is on, a5a5a5a5 not "
			    "answered)\n", rx[0], rx[1], rx[2], rx[3], tx[0], tx[1], tx[2], tx[3]);
		}
		if (re25 != 0) {
			uint32_t re = (uint32_t)((uint64_t)re25 * 65536 / 1000);
			uint8_t set[] = { 0x00, 0x81, 0x05, (uint8_t)(re >> 16), (uint8_t)(re >> 8), (uint8_t)re,
				          (uint8_t)(re >> 16), (uint8_t)(re >> 8), (uint8_t)re };

			say("sound: tfadsp: the coil at 25 C, from the amplifier's own memory: %u mohm\n", re25);
			tfadsp.calibrated = tfadsp_message("tfadsp: the coil's resistance", set, sizeof(set));
			if (!tfadsp.calibrated) {
				tfadsp.turn = 0;        /* (again at the next look: never louder without it) */
			}
		} else {
			say("sound: tfadsp: the amplifier has no calibration of the coil: no louder\n");
		}
		return;
	}
	if (turn > 1) {
		unsigned was = (turn - 2) % 3;

		if (!tfadsp_get(asks[was].what, MI2S_PORT, TFADSP_RX, TFADSP_RESULT, a, sizeof(a))) {
			return;
		}
		tfadsp.looks++;
		if (was == 0) {
			bool ok = a[0] == 0x05 && a[1] == 0x11 && a[2] == 0x00;

			tfadsp.alive += ok;
			if (!ok) {
				say("sound: tfadsp: version %02x%02x%02x: NOT ANSWERED\n", a[0], a[1], a[2]);
			}
		} else {
			if (was == 1) {
				int32_t celsius = tfadsp_word(a + 9);
				bool ok = tfadsp_measured(celsius, tfadsp.celsius, tfadsp.status);

				tfadsp.measured += ok;
				if (!command_quiet) {
					say("sound: tfadsp: coil %d.%02d C, %u mohm, status %#x: %s\n", celsius / TFADSP_DEGREE,
				    (celsius < 0 ? -celsius : celsius) % TFADSP_DEGREE * 100 / TFADSP_DEGREE,
				    (uint32_t)((uint64_t)(uint32_t)tfadsp_word(a + 3) * 1000 / 65536), tfadsp.status, ok ? "measured" : "NOT MEASURED");
				}
				tfadsp.celsius = celsius;
				tfadsp_judge(celsius, ok);
			} else {
				tfadsp.status = (uint32_t)tfadsp_word(a + 3);
			}
		}
	}
	tfadsp_message(asks[(turn - 1) % 3].what, asks[(turn - 1) % 3].message, sizeof(asks[0].message));
}

/* The feedback taken away in the middle of the sound, to see what the module's answers then say. */
static void
tfadsp_break(void)
{
	uint16_t stop[2] = { TFADSP_FEEDBACK_PORT, 0 };
	uint32_t bypass = 1;

	say("sound: tfadsp: FAULT %u FROM HERE ON\n", tfadsp.fault);
	if (tfadsp.fault == 1) {
		command("tfadsp: the feedback port, stopped for a test", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		tfadsp.feedback_on = false;
	} else {
		afe_port_param("tfadsp: the module bypassed for a test", MI2S_PORT, TFADSP_RX, TFADSP_BYPASS, &bypass, sizeof(bypass));
	}
	tfadsp.fault = 0;
}

/*
 * Loud sound and nothing measured, with the speaker's port running: first the module is only told to work, then (or at once, with the
 * feedback port known to be down) that port is set up anew; the resistance is sent again. Three times, until the coil is measured again.
 */
#define TFADSP_REPAIRS          3

static void
tfadsp_repair(void)
{
	uint16_t port[2] = { TFADSP_FEEDBACK_PORT, 0 };
	uint32_t bypass = 0;

	if (tfadsp.repairs >= TFADSP_REPAIRS) {
		return;
	}
	tfadsp.repairs++;
	say("sound: tfadsp: put right, try %u of %u\n", tfadsp.repairs, TFADSP_REPAIRS);
	if (tfadsp.repairs > 1 || !tfadsp.feedback_on) {
		if (tfadsp.feedback_on) {
			command("tfadsp: the feedback port, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, port, sizeof(port), 0, NULL);
		}
		tfadsp_feedback();
	}
	afe_port_param("tfadsp: the module, not bypassed", MI2S_PORT, TFADSP_RX, TFADSP_BYPASS, &bypass, sizeof(bypass));
	tfadsp.calibrated = false;
	tfadsp.turn = 0;
	tfadsp.blind_ms = 0;
}

/* While the amplifiers play (since `began'), as often as the caller likes. */
static void
tfadsp_tick(uint64_t now, uint64_t began)
{
	if (!tfadsp.on || now - tfadsp.last_look < TFADSP_LOOK_US) {
		return;
	}
	tfadsp.last_look = now;
	if (tfadsp.blind_ms >= TFADSP_BLIND_MS) {
		tfadsp_distrust("nothing measured");
		tfadsp_repair();
	}
	if (tfadsp.fault != 0 && (tfadsp.louder == 0 || tfadsp.trusted) &&
	    now - (tfadsp.louder == 0 ? began : tfadsp.trusted_since) >= 3000000) {
		tfadsp_break();
	}
	command_quiet = level == 4 && tfadsp.wanted < 2;
	tfadsp_look();
	command_quiet = false;
}

/* The test signal: noise with less and less above 500 Hz, at about -20 dBFS (its average, not its peaks). */
static int16_t
tfadsp_noise(void)
{
	static uint32_t random = 1;
	static int32_t level;

	random = random * 1664525u + 1013904223u;
	level += ((int32_t)(int16_t)(random >> 16) - level) / 16;
	return (int16_t)level;
}

#endif /* HAKIOS_TFADSP_H */
