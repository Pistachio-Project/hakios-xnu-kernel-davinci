/*
 * The microphones of an SM7150 phone with a WCD937x codec (the Mi 9T, "davinci"): what is known of its
 * audio subsystem's wiring, and the few rules of arithmetic mic.c needs for it, kept apart from the driver
 * so that a host test can run them. Nothing here touches a register.
 *
 * Where each number is from (the vendor's open kernel for the SM6150 family, techpack/audio, and the Mi 9T's
 * own device tree as Android runs it; all of it read, none of it run on this phone yet):
 *   the blocks      bolero-cdc: tx-macro@62ec0000, va-macro@62f20000, the TX SoundWire master swrm-io-base 62ed0000,
 *                   lpi_pinctrl@62b40000 (qcom,lpi-offset-tbl: pin n at n * 0x1000)
 *   the pins        tx_swr_{clk,data1,data2}_active: gpio18 func2, gpio19 func3, gpio20 func2, 8 mA, bias-bus-hold
 *   the slew        bolero's slew_rate_reg1/2 0x62B6F000/0x62B6F004, values 0x3333/0xF, written once when bolero probes
 *   the reset       lpi_wcd937x_reset_{active,sleep}: LPI gpio24, func2, 16 mA, output high / (no bias) low
 *   the TX device   wcd937x_tx_slave reg = <0x0 0x01170223>
 * The mic=1 and mic=2 levels only read and bring the link up; the codec's own registers are not written at
 * these levels. mic=3 and mic=4 take the main microphone through to the DSP, and the numbers for that are below too:
 *   the routes      sm6150-audio-overlay.dtsi: AMIC1 <- MIC BIAS1 ("Analog Mic1"), AMIC3 <- MIC BIAS3 ("Analog Mic3"), the
 *                   machine's routes "TX SWR_ADC0" <- "ADC1_OUTPUT" and "TX SWR_ADC2" <- "ADC2_OUTPUT"; wcd937x.c: ADC1 <- AMIC1,
 *                   ADC2 <- "ADC2 MUX" (TX_NEW_TX_CH2_SEL bit 7: INP2 = AMIC2, INP3 = AMIC3); tx-macro.c: TX SMIC MUX
 *                   ZERO 0, ADC0 1, ADC1 2, ADC2 3, ADC3 4
 *   the ports       qcom,tx_swr_ch_map <0 18 1 0 18> (the codec's port 0, ADC1, to the master's type 18) and <1 19 1 0 20> (port 1,
 *                   ADC2, type 20); the master's qcom,swr-port-mapping <2 18 1> and <3 20 1>: master ports 2 and 3, channel 1
 *   the frames      swrm_port_config.h tx_frame_params_superset, indexed by the master's port MINUS ONE (swrm_get_master_port():
 *                   "id 0 corresponds to master port 1"): { si 3, offsets 1 0 } for master port 2, { 3, 2 0 } for port 3
 *   the DSP         msm-pcm-routing: every MultiMedia mixer has TX_CDC_DMA_TX_3 (AFE port 0xb037, the codec DAI "tx_macro_tx1",
 *                   TX_AIF1) and TX_CDC_DMA_TX_4 (0xb039, "tx_macro_tx2", TX_AIF2); the TX macro's decimator n is bit n of the
 *                   port's channel mask (tx_macro_get_channel_map())
 * A board that is not the Mi 9T gets none of it (mic937_board_is_ours()).
 */
#ifndef HAKIOS_MIC_SM7150_H
#define HAKIOS_MIC_SM7150_H

#define MIC937_TX_MACRO         0x62ec0000u
#define MIC937_VA_MACRO         0x62f20000u
#define MIC937_TX_SWR           0x62ed0000u
#define MIC937_LPI              0x62b40000u
#define MIC937_LPI_STRIDE       0x1000u
#define MIC937_LPI_SIZE         0x20000u        /* pinctrl-lpi.c's LPI_ADDRESS_SIZE: 32 pins, and gpio24's at 0x18000 */
#define MIC937_SLEW_REG1        0x62b6f000u     /* (one page holds both) */
#define MIC937_SLEW_REG2        0x62b6f004u
#define MIC937_SLEW_VAL1        0x3333u
#define MIC937_SLEW_VAL2        0x000fu
#define MIC937_RESET_GPIO       24u
#define MIC937_RESET_FUNCTION   2u
#define MIC937_RESET_MA         16u
#define MIC937_TX_ID_LOW        0x01170223u     /* the low 32 bits of the TX device's ID: its part and class */
#define MIC937_PIN_COUNT        3u

/* LPASS pin register 0 (the pinctrl-lpi.c's LPI_GPIO_REG_VAL_CTL): [1:0] pull, [5:2] function, [8:6] drive, [9] the level it drives */
#define LPI_PULL_NONE           0u
#define LPI_PULL_DOWN           1u
#define LPI_PULL_KEEPER         2u              /* "bias-bus-hold" */
#define LPI_PULL_UP             3u
#define LPI_CFG_MASK            0x3ffu
#define LPI_CFG_LEVEL           (1u << 9)
/* register 4 (LPI_GPIO_REG_DIR_CTL): bit 1 makes the pin an output */
#define LPI_DIR_OUTPUT          (1u << 1)

struct mic937_pin {
	uint8_t gpio, function, drive_ma, pull;
};

/* the TX SoundWire's pins: the clock first, then its two data lines */
static const struct mic937_pin mic937_swr_pins[MIC937_PIN_COUNT] = {
	{ 18, 2, 8, LPI_PULL_KEEPER },
	{ 19, 3, 8, LPI_PULL_KEEPER },
	{ 20, 2, 8, LPI_PULL_KEEPER },
};

/* the drive field of a strength in mA (pinctrl-lpi.c: mA / 2 - 1); 0xff for one the pins do not have (2 to 16 mA, even) */
static inline unsigned
mic937_drive_field(unsigned ma)
{
	return ma >= 2 && ma <= 16 && (ma & 1) == 0 ? ma / 2 - 1 : 0xffu;
}

/*
 * A pin's register 0, from what it holds: its low ten bits made as asked (the function, the drive, the pull and, for an
 * output, the level it drives), the rest left. 0xffffffff for a function or drive the pin does not have.
 */
static inline uint32_t
mic937_lpi_cfg(uint32_t found, unsigned function, unsigned drive_ma, unsigned pull, bool output, unsigned level)
{
	unsigned drive = mic937_drive_field(drive_ma);

	if (function > 5 || drive == 0xffu || pull > 3) {
		return 0xffffffffu;
	}
	return (found & ~LPI_CFG_MASK) | pull | function << 2 | drive << 6 | (output && level ? LPI_CFG_LEVEL : 0);
}

/* where pin `gpio`'s registers are, from the block's start; `gpio` is one of the subsystem's 32 */
static inline uint32_t
mic937_lpi_offset(unsigned gpio)
{
	return gpio < 32 ? gpio * MIC937_LPI_STRIDE : 0xffffffffu;
}

/* is this ID (the master's ENUMERATOR_SLAVE_DEV_ID_2 << 32 | _1) the codec's TX device? Its upper bits (version, instance) are read, not judged. */
static inline bool
mic937_tx_id_is_ours(uint64_t id)
{
	return (id & 0xffffffffull) == MIC937_TX_ID_LOW;
}

/* EFUSE_REG_0 bits [4:1]: the variant (wcd937x.c: 0 is a WCD9370, 5 a WCD9375) */
static inline const char *
mic937_variant_name(uint8_t efuse)
{
	switch ((efuse & 0x1e) >> 1) {
	case 0:
		return "WCD9370";
	case 5:
		return "WCD9375";
	default:
		return "a variant not known";
	}
}

/* strings, compared without the kernel's library (this header is read by the host's test as well) */
static inline bool
mic937_same(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != 0 && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* the one board these numbers are for: the Mi 9T, an SM7150 */
static inline bool
mic937_board_is_ours(const char *name, const char *soc)
{
	return mic937_same(name, "davinci") && mic937_same(soc, "sm7150");
}

/* what the boot-arg mic=N does on this board: 1 a look, 2 the codec answering, 3 listening for mic_secs, 4 Darwin's microphone */
static inline unsigned
mic937_level(unsigned asked)
{
	return asked > 4 ? 4 : asked;
}

/* ---- mic=3 and mic=4: which microphone, and the numbers of its way to the DSP ---------------------------------- */

#define MIC937_PORT_TX3         0xb037u         /* AFE_PORT_ID_TX_CODEC_DMA_TX_3: the codec DAI tx_macro_tx1 (TX_AIF1 capture) */
#define MIC937_PORT_TX4         0xb039u         /* AFE_PORT_ID_TX_CODEC_DMA_TX_4: tx_macro_tx2 (TX_AIF2 capture) */
#define MIC937_DEC_MAX          7u              /* the TX macro's decimators 0..7 */
#define MIC937_GAIN_MAX         20u             /* "ADC1 Volume" / "ADC2 Volume": 0..20 */
#define MIC937_GAIN_DEFAULT     6u
/*
 * The TX macro's digital volume of the decimator ("TX_DEC0 Volume" .. "TX_DEC7 Volume", TX_VOL_CTL, 0x40c + 0x80 * n): the
 * vendor's tx-macro.c declares it SOC_SINGLE_S8_TLV(name, reg, -84, 40, digital_gain): a signed byte, the control's value being
 * the register's minus -84 (so the control reads 84 at register 0, which is what the register held on the phone: l.33154 of
 * logs/015157-run.log), and the control's range, -84..40, is the range in dB: one step a dB, so the register is -84..+40 dB.
 * (The TLV object in that file, DECLARE_TLV_DB_SCALE(digital_gain, 0, 1, 0), says 0.01 dB a step; it is the placeholder every
 * bolero macro of the tree carries and it is not what the range names. The 1 dB is the reading of the range, not something this
 * tree proves: the next run's levels show the step.) Only the positive half is taken here (mic_vol=0..40).
 *
 * The default is +20 dB, from the run of logs/015157-run.log: the loudest 0.5 s window was -48.0 dBFS rms with a peak of 912
 * (-31 dBFS), the others -57 to -73 dBFS, at gain 6 and volume 0. Speech at 30 cm should be -20 to -30 dBFS rms (peaks 15 to 18
 * dB above that): +20 dB takes -48 to -28, -57 to -37, the peak of 912 to -11 dBFS (a loud talker at 10 cm, 10 dB more, still
 * peaks at -1 dBFS: at the edge, not clipped), and the noise floor of -70 to -73 to about -50. +24 would centre the speech
 * better and clip a loud close one; +20 is the side that does not clip.
 *
 * The analog gain is left at 6: wcd937x.c declares "ADC1 Volume" SOC_SINGLE_TLV(.., 0, 20, 0, analog_gain) with
 * DECLARE_TLV_DB_SCALE(analog_gain, 0, 25, 1): 0.25 dB a step, 0..20 is 0..5 dB, so the whole analog range is 5 dB, 17 dB or more
 * short of what is missing, and each step buys 0.25 dB (if that TLV is right; if a step were a dB the default 6 would already
 * be 6 dB of it and the digital volume still the lever that is certain). The digital volume is after the ADC, in the 16-bit path.
 */
#define MIC937_DARWIN_FULL_WINDOWS      60u     /* a Darwin recording's first 30 s: every 0.5 s window is said (then every 5 s) */
#define MIC937_VOL_MAX          40u
#define MIC937_VOL_DEFAULT      20u

/* whether the `windows'th half second of a recording (1 on) is said: Darwin's recordings the first 30 s each and every 5 s after,
 * a run's own the first 20 s and every 5 s after */
static inline bool
mic937_window_said(bool for_darwin, unsigned windows)
{
	return windows <= (for_darwin ? MIC937_DARWIN_FULL_WINDOWS : 40u) || windows % 10 == 0;
}

/* 20 log10(v / 32768) in tenths of a dB, by a table of halvings (6.02 dB each) and a line between them: good enough to tell loud
 * from quiet (within 0.3 dB). 0 is -999 (silence). */
static inline int
mic937_dbfs10(uint32_t v)
{
	int tenths = 0;

	if (v == 0) {
		return -999;
	}
	if (v > 32768) {
		v = 32768;      /* (full scale: 32768 - v below would wrap) */
	}
	while (v < 16384) {
		v *= 2;
		tenths -= 60;
	}
	return tenths - (int)((32768 - v) * 60 / 16384);
}

/* a tenth-of-a-dB number's parts for "%s%u.%u": its sign, its whole and tenth (so that -0.5 does not print as 0.5) */
static inline const char *
mic937_db_sign(int t)
{
	return t < 0 ? "-" : "";
}

static inline unsigned
mic937_db_whole(int t)
{
	return (unsigned)(t < 0 ? -t : t) / 10;
}

static inline unsigned
mic937_db_tenth(int t)
{
	return (unsigned)(t < 0 ? -t : t) % 10;
}
#define MIC937_MICB_MV          2750u           /* qcom,cdc-micbias1-mv and -micbias3-mv of the Mi 9T's overlay (live: 0xabe) */
#define MIC937_MICB2_MV         1800u           /* qcom,cdc-micbias2-mv (live: 0x708) */
#define MIC937_SAMPLE_INTERVAL  3u              /* tx_frame_params_superset: 48 kHz on the 50 x 16 frame at 9.6 MHz */

/* the boot-arg mic_port=N: 3 is TX_CDC_DMA_TX_3, 4 TX_CDC_DMA_TX_4; 0 for another */
static inline unsigned
mic937_port_for(unsigned n)
{
	return n == 3 ? MIC937_PORT_TX3 : n == 4 ? MIC937_PORT_TX4 : 0;
}

/* a mic bias's register field: (mV - 1000) / 50 (wcd937x_get_micb_vout_ctl_val(): 1000 to 2850 mV), 0xff for another voltage */
static inline unsigned
mic937_micb_field(unsigned mv)
{
	return mv >= 1000 && mv <= 2850 ? (mv - 1000) / 50 : 0xffu;
}

/* one way from a microphone to the TX macro: mic_input=1 (AMIC1, the default), 3 (AMIC3); 0 is the same ADC with the decimator on ZERO */
struct mic937_route {
	uint8_t amic;           /* the analog input */
	uint8_t adc;            /* the codec's ADC (1 or 2) */
	uint8_t smic;           /* TX SMIC MUX's value for it: ADC0 is 1, ADC2 is 3 (0: ZERO) */
	uint8_t micbias;        /* MIC BIAS n */
	uint8_t codec_port;     /* the codec's data port, 0-based (the slave's DP(n+1)) */
	uint8_t master_port;    /* the master's port, 1-based */
};

/* false for an input there is no route for (AMIC2 is the headset's: its BCS port is not written) */
static inline bool
mic937_route_for(unsigned input, struct mic937_route *route)
{
	switch (input) {
	case 0:
	case 1:
		*route = (struct mic937_route){ 1, 1, (uint8_t)input, 1, 0, 2 };
		return true;
	case 3:
		*route = (struct mic937_route){ 3, 2, 3, 3, 1, 3 };
		return true;
	}
	return false;
}

/* a master port's { sample interval, offset 1, offset 2 }: tx_frame_params_superset[port - 1]; 0xff for a port the table does not have */
struct mic937_frame {
	uint8_t interval, offset1, offset2;
};

static inline struct mic937_frame
mic937_frame_for(unsigned master_port)
{
	static const struct mic937_frame table[5] = { { 0xff, 0xff, 0xff }, { 3, 1, 0 }, { 3, 2, 0 }, { 3, 1, 0 }, { 3, 0, 0 } };

	if (master_port < 1 || master_port > 5) {
		return (struct mic937_frame){ 0xff, 0xff, 0xff };
	}
	return table[master_port - 1];
}

/* a decimator's registers (tx-macro: path stride 0x80, mux stride 8): the TX macro's page offsets */
#define MIC937_DEC_PATH_CTL(n)          (0x400u + 0x80u * (n))
#define MIC937_DEC_PATH_CFG0(n)         (0x404u + 0x80u * (n))
#define MIC937_DEC_VOL_CTL(n)           (0x40cu + 0x80u * (n))
#define MIC937_DEC_PATH_SEC2(n)         (0x418u + 0x80u * (n))
#define MIC937_DEC_MUX_CFG0(n)          (0x100u + 8u * (n))
#define MIC937_DEC_MUX_CFG1(n)          (0x104u + 8u * (n))

/* ---- the motor's tone, to tell the path works: a Goertzel filter at 175.5 Hz, 48 kHz, in integers ---------------------- */

#define MIC937_TONE_COEFF       536729250ll     /* 2 cos(2 pi 175.5 / 48000) in 28 bits */
#define MIC937_TONE_K           (536870912ll - MIC937_TONE_COEFF)       /* 2 - that: 141662 */
#define MIC937_WINDOW_FRAMES    24000u          /* half a second: the log's step and the tone's window */

struct mic937_tone {
	int64_t s1, s2;
	uint32_t n;
};

static inline void
mic937_tone_add(struct mic937_tone *t, int16_t x)
{
	/*
	 * (COEFF * s1) >> 28, as 2 s1 + (-K s1 >> 28): the same number, bit for bit, without the product that overflows. A tone of
	 * 175.5 Hz at full scale (clipped) for the whole window takes the state past 2^34, and COEFF * s1 past 2^63; K * s1 stays
	 * under 2^52.
	 */
	int64_t s0 = (int64_t)x + 2 * t->s1 + ((-MIC937_TONE_K * t->s1) >> 28) - t->s2;

	t->s2 = t->s1;
	t->s1 = s0;
	t->n++;
}

static inline uint32_t
mic937_isqrt(uint64_t x)
{
	uint64_t r = 0, bit = 1ull << 62;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

/* the tone's amplitude (the peak of a sine of 175.5 Hz that would give this much) in the window so far, in sample units */
static inline uint32_t
mic937_tone_amplitude(const struct mic937_tone *t)
{
	int64_t a = t->s1, b = t->s2, power;
	unsigned shift = 0;

	while (((a < 0 ? -a : a) >> shift) > (1 << 27) || ((b < 0 ? -b : b) >> shift) > (1 << 27)) {
		shift++;
	}
	a >>= shift;
	b >>= shift;
	power = a * a + b * b - ((MIC937_TONE_COEFF * a) >> 28) * b;
	if (power < 0 || t->n == 0) {
		return 0;
	}
	return (uint32_t)(2 * ((uint64_t)mic937_isqrt((uint64_t)power) << shift) / t->n);
}

/*
 * mic_tap=1 (the motor from 2 s to 3 s of listening): the tone in the half-second windows heard, `windows' of them, `tone' each
 * one's amplitude. It is SEEN when the strongest of the windows from 2.0 s to 3.5 s (4..6) is at least 30 and three times the
 * strongest of those from 0.5 s to 2.0 s (1..3). False for a run too short to say (fewer than 7 windows).
 */
static inline bool
mic937_tap_seen(const uint32_t *tone, unsigned windows, uint32_t *before, uint32_t *during)
{
	*before = *during = 0;
	if (windows < 7) {
		return false;
	}
	for (unsigned i = 1; i <= 3; i++) {
		*before = tone[i] > *before ? tone[i] : *before;
	}
	for (unsigned i = 4; i <= 6; i++) {
		*during = tone[i] > *during ? tone[i] : *during;
	}
	return *during >= 30 && *during >= 3 * *before;
}


/*
 * The headphone jack (boot-arg jack=1): MBHC, the codec's multi-button headset control. Every number here is from the vendor's
 * techpack/audio (reference/sm6150-audio/k/techpack/audio/asoc/codecs): wcd937x/wcd937x-registers.h (WCD937X_BASE_ADDRESS 0x3000),
 * wcd937x/wcd937x-mbhc.c (the wcd_mbhc_registers table, mbhc_cb), wcd-mbhc-v2.c (wcd_mbhc_initialise(), wcd_mbhc_swch_irq_handler()),
 * wcd-mbhc-adc.c (the ADC typing: wcd_measure_adc_continuous(), wcd_mbhc_get_plug_from_adc()) and sm6150.c (the thresholds: v_hs_max 1600).
 * The phone's device tree: the sound node's qcom,msm-mbhc-hphl-swh = <1>, qcom,msm-mbhc-gnd-swh = <1>.
 * The plug-detect interrupt is WCD937X_IRQ_MBHC_SW_DET (wcd937x.c: DIGITAL_INTR_STATUS_0 bit 0x10); here that status is read, with the
 * switch level (RESULT_3 bit 4, wcd_swch_level_remove(): 1 = nothing in the jack), by polling.
 */
#define JACK937_ANA_MBHC_MECH           0x3014u         /* 0x80 L_DET_EN, 0x40 GND_DET_EN, 0x20 MECH_DETECTION_TYPE, 0x10 HPHL_PLUG_TYPE,
                                                         * 0x08 GND_PLUG_TYPE, 0x04 HS_L_DET_PULL_UP_COMP_CTRL, 0x01 SW_HPH_LP_100K_TO_GND */
#define JACK937_ANA_MBHC_ELECT          0x3015u         /* 0x80 FSM_EN, 0x70 BTN_ISRC_CTL, 0x06 ELECT_SCHMT_ISRC, 0x01 the mbhc bias */
#define JACK937_ANA_MBHC_ZDET           0x3016u
#define JACK937_ANA_MBHC_RESULT_3       0x3019u         /* 0x80 HPHL schmitt, 0x40 HPHR schmitt, 0x20 MIC schmitt, 0x10 SWCH_LEVEL_REMOVE, 0x08 HS comp, 0x07 button */
#define JACK937_ANA_MICB2               0x3023u         /* 0x3f vout (1000 mV + 50 mV * n), 0xc0 enable (0x40) */
#define JACK937_ANA_MICB2_RAMP          0x3024u         /* mbhc_micb_ramp_control(): 0x1c <- 0x0c, then 0x80 <- 0x80 */
#define JACK937_MBHC_NEW_CTL_1          0x3120u         /* 0x80 the MBHC clock, 0x10 ADC_MODE, 0x08 ADC_EN, 0x04 DETECTION_DONE, 0x03 BTN_DBNC */
#define JACK937_MBHC_NEW_CTL_2          0x3121u         /* 0x70 MUX_CTL (1 = IN2P), 0x03 HS_VREF */
#define JACK937_MBHC_NEW_PLUG_DETECT    0x3122u         /* 0x0f INSREM_DBNC */
#define JACK937_MBHC_NEW_ADC_RESULT     0x3126u
#define JACK937_MBHC_NEW_INT_MECH_DET   0x31b1u         /* 0x1f HS_L_DET_PULL_UP_CTRL: 0x08 = 2.0 uA (HS_PULLUP_I_2P0_UA) */
#define JACK937_INTR_STATUS_0           0x346eu         /* 0x10 IRQ_MBHC_SW_DET */
#define JACK937_IRQ_SW_DET              0x10u
#define JACK937_SWCH_LEVEL_REMOVE       0x10u
#define JACK937_HS_VREF_VAL             2u              /* (v_hs_max 1600 - HS_VREF_MIN_VAL 1400) / 100 */
#define JACK937_MICB2_VOUT              16u             /* micb2 1800 mV: (1800 - 1000) / 50 */
#define JACK937_ADC_MICBIAS_MV          1800u           /* WCD_MBHC_ADC_MICBIAS_MV */
#define JACK937_ADC_HPH_THRESHOLD_MV    75u             /* below: a headphone */
#define JACK937_ADC_HS_THRESHOLD_MV     1700u           /* above: high impedance (line out); between: a headset. (the tree's default; violet uses 2550) */

enum jack937_state { JACK937_UNPLUGGED, JACK937_HEADPHONE, JACK937_HEADSET, JACK937_HIGH_HPH };

/* wcd_get_voltage_from_adc(): ADC_RESULT * 12.5 mV * micbias / 1.8 V */
static inline uint32_t
jack937_adc_mv(uint8_t adc, uint32_t micbias_mv)
{
	return (uint32_t)adc * 125u * micbias_mv / (JACK937_ADC_MICBIAS_MV * 10u);
}

/* wcd_mbhc_get_plug_from_adc() (the thresholds scale with the micbias; here it is 1800 mV) */
static inline enum jack937_state
jack937_type(uint32_t mv)
{
	return mv < JACK937_ADC_HPH_THRESHOLD_MV ? JACK937_HEADPHONE : mv > JACK937_ADC_HS_THRESHOLD_MV ? JACK937_HIGH_HPH : JACK937_HEADSET;
}

#endif
