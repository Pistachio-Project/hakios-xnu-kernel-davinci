/*
 * Bluetooth on a WCN3990 -- the Mi 9T's (davinci) radio chip, whose Bluetooth side is a Qualcomm controller on a QUP
 * GENI UART and whose power is regulators only (no enable pin, no reset pin: Android's own log says "bt-reset-gpio / 3P3 /
 * 1P3 / clock not provided"). A first step, a ladder of levels (see the boot-args below, all off by default), each of
 * which says in the log how far it got:
 *
 *   -1  look: the clock controller's registers of the engine's clock (and whether its DFS table is on), the UART's four
 *       pins, the engine's own registers if its clocks happen to be on. Reads only.
 *    1  the engine's clocks voted, its source put at 7.3728 MHz (or, with DFS on, the level of the table that is), the
 *       engine read: protocol (must be UART), FIFOs. Nothing is powered: the chip stays as it is.
 *    2  the chip powered (the four regulators the Android device tree names, then the RF reference clock), the power pulses
 *       Linux gives a wcn399x (2400 baud 0xc0, 115200 baud 0xfc, 100 ms, the port opened again with flow control: bt_wcn_pulse=0
 *       leaves them out), the UART set up, HCI_Reset answered by the chip's ROM, the version asked. A scan can follow it.
 *    3  the firmware: the patch and the configuration of the phone's chip (crbtfw21.tlv, crnv21.bin in the small image's
 *       fw/, named by the ROM version the chip says: 0x201 -> 21), as Linux's btqca.c sends them: the whole file in segments of
 *       243 bytes (command 0xfc00, sub-command 0x1e), the patch's download mode (3 in the phone's file) saying that only the last
 *       segment is answered (the others' answers, if the chip sends any, are thrown away and counted), 10 ms, then the
 *       configuration with every segment answered; its tags 17 (the baud code to 115200, the software flow control bit off), 27
 *       (in-band sleep off) changed in a RAM copy for a first run; HCI_Reset; the version asked again (the patch's own); the
 *       address (the loader's, /chosen mac-address-bluetooth0) written (0xfc14) and read back, also after another HCI_Reset.
 *       At level 4 the link goes to 3 Mbaud (bt_wcn_baud=N: another, 0: stays at 115200): the engine's 7.3728 MHz source reaches 230400 at the most (32
 *       clocks a bit), the others come from entries of the clock generator's table (board/bluetooth.h btw_source_at: 102.4 MHz for the
 *       3.2 Mbaud the stock configuration asks for, 300 MHz x 128/375) and are put back at the end. The controller's SoC debug log (ACL
 *       packets of handle 0x2edc that logs/020117-run.log showed after the patch) is skipped as Linux does and turned off (0xfc17).
 *
 * At levels up to 3 the chip is powered down and everything put back before the thread ends. Level 4 does all of level 3 (the scan
 * only when bt_wcn_scan asks), reads the address the chip has, and hands the powered chip to Darwin's bluetoothd through board/bt_host.c
 * (include/board/bt.h: whole H4 packets through this UART, the SoC debug log packets skipped, vendor commands answered in the
 * kernel and never sent to it); the chip then stays powered and the UART as it is until the way back to the loader. The pure parts -- commands, events, the file, the
 * names, the DFS arithmetic -- are in <sys/board/bluetooth.h>, tested on a host (workbench/bluetooth_test.c).
 *
 * The wiring is this board's, written below (a bluetooth { } of board.dts is the next step; board/bt_uart.c is for chips
 * that have an enable pin). Register layouts: Linux drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c,
 * drivers/bluetooth/btqca.{c,h}, hci_qca.c, drivers/clk/qcom/clk-rcg2.c. Nothing here writes a partition, firmware or
 * calibration: the chip's firmware files are read from the RAM disks.
 */
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <libkern/OSAtomic.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/board/bluetooth.h>
#include <sys/board/bt.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"
#include "log.h"
#include "bt_hci.h"
#include "bt_qca.h"

extern int hakios_rpmh_vreg_set(const char *res, unsigned mv);         /* board/sm7150_rpmh.c */
extern int hakios_rpmh_vreg_off(const char *res);
extern int hakios_rpmh_rfclk_enable(const char *res);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);     /* board/image.c */

/* ---- this board's wiring: Android's davinci device tree (qupv3_se3_4uart = hsuart0, bt_wcn3990) and gcc-sdmmagpie.c ---- */
#define SE_BASE         0x88c000u       /* qupv3_se3_4uart, ttyHS0 at MMIO 0x88c000 */
#define WRAP_BASE       0x8c0000u       /* QUP wrapper 0 */
#define GCC_SIZE        0x60000u
#define CLOCK_HALT_0    0x17004u        /* gcc_qupv3_wrap_0_m_ahb_clk */
#define CLOCK_HALT_1    0x17008u        /* ... s_ahb_clk */
#define CLOCK_HALT_2    0x173c0u        /* gcc_qupv3_wrap0_s3_clk */
#define RCG_BASE        0x173c4u        /* its root clock generator's CMD_RCGR */
#define VOTE_REGISTER   0x5200cu
#define VOTE_BITS       ((1u << 9) | (1u << 8) | (1u << 6) | (1u << 7) | (1u << 13))
#define PIN_COUNT       4
#define PIN_FUNCTION    1               /* qup03 */
#define RF_CLOCK        "rfclka2"
#define SOURCE_HZ       7372800u        /* GPLL0_OUT_EVEN 300 MHz x 384/15625: 16 x 115200 x 4 */

static const unsigned pins[PIN_COUNT] = { 38, 39, 40, 41 };     /* CTS, RTS, TX, RX */
static const unsigned pulls[PIN_COUNT] = { 0, 1, 3, 0 };        /* none, down, up, none: Android's biases (PULL_*) */

/* The four rails of the chip's Bluetooth side (bt_wcn3990: io, xtal, core, pa) and the digital rail the Wi-Fi side of the chip
 * is given too. SHARED: Wi-Fi's own (board/sm7150_mpss.c votes the same values on the same resources), so never turned off
 * here when Wi-Fi may be running (boot-arg mpss). The io rail (L10A) is never turned off here: Android's tree gives it to the
 * WCD937x codec as well (cdc-vdd-ldo-rxtx-supply and cdc-vddpx-1-supply, a static supply of the codec's), and the boot chain
 * may have it on for that; a 1.8 V LDO left on costs nothing. */
static const struct { const char *res; unsigned mv; bool shared; } rails[] = {
	{ "ldoa10", 1800, false },      /* pm6150_l10: io, 1.72-1.83 V */
	{ "ldoa9", 640, true },         /* pm6150_l9: the chip's digital rail */
	{ "ldoc1", 1800, true },        /* pm6150l_l1: xtal */
	{ "ldoc2", 1304, true },        /* pm6150l_l2: core, 1.245-1.35 V */
	{ "ldoc10", 3312, true },       /* pm6150l_l10: pa */
};
#define RAIL_COUNT      ((unsigned)(sizeof(rails) / sizeof(rails[0])))

static vm_offset_t se, gcc, tlmm, wrapper;
static volatile bool returning, stopping;
static bool uart_changed, pins_changed, rcg_changed, rf_added;
static uint32_t added_votes, saved_rcg[5], saved_pins[PIN_COUNT];
static unsigned rails_voted;                    /* a bit per rail: asked for, whether or not RPMh answered */
static bool shared_ours;                        /* Wi-Fi is not running: the shared rails are this run's too, and go off with it */
static bool dfs_on;
static bool rfr_hold;                           /* RFR held "not ready" by the baud change (baud_up): uart_init keeps it so */
static int dfs_level;
static bool pulse_asked, probe_asked;           /* bt_wcn_pulse; bt_wcn_probe */
static unsigned pulse_sampling = 32;             /* the sampling the pulse sequence last used: the power-off pulse is sent with it */
static uint32_t source_hz = SOURCE_HZ;          /* the engine's clock now: the first entry of the table (btw_source_at) until bt_wcn_baud moves it */
static unsigned cur_sampling = 32;              /* the sampling the engine was last set up with */
static unsigned host_baud = BTW_BAUD_INIT;      /* the baud the engine runs the UART at now */
static unsigned debug_packets, debug_bytes;     /* the controller's SoC debug log (ACL handle 0x2edc) skipped */
static unsigned file_baud;                      /* the baud the configuration file asks for (its tag 17, as the file is); 0 when not read */
static struct btw_version version;
static bool have_version;                       /* the version came with the pulse sequence's own tries */
static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
static const uint8_t getver[] = { 1, 0, 0xfc, 1, 0x19 };
static unsigned reached;                        /* the BTW_* steps done */
static const char *stopped_at;                  /* where it stopped: NULL when it did what was asked */
#define HAKIOS_TLMM tlmm
#include "tlmm.h"

#define SE(r) (se + (r))
#define RCG(r) (gcc + RCG_BASE + (r))
#define VOTE (gcc + VOTE_REGISTER)
#define START (1u << 27)
#define M_DONE 1u
#define M_ERRORS 0x3300002eu  /* command failure, overrun, illegal command, command abort */
#define M_CANCELLED (1u << 4)
#define M_ABORTED (1u << 5)
#define S_ERRORS 0x3300002eu

/* a wait that sleeps, or spins when the other cores are stopped (the way back to the loader) */
static void
waitus(uint32_t us)
{
	if (returning) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

static void
waitms(uint32_t ms)
{
	waitus(ms * 1000);
}

/* ---- the chip's power ------------------------------------------------------------------------------------------ */

/* RPMh's helper says EBUSY when someone else (Wi-Fi) is in the middle of a vote: tried again, for a bounded while */
static int
rail_call(const char *res, unsigned mv, bool on)
{
	int error = EBUSY;

	for (unsigned i = 0; i < (returning ? 3u : 50u); i++) {
		error = on ? hakios_rpmh_vreg_set(res, mv) : hakios_rpmh_vreg_off(res);
		if (error != EBUSY) {
			break;
		}
		waitms(returning ? 1 : 10);
	}
	return error;
}

static bool
power_on(void)
{
	for (unsigned i = 0; i < RAIL_COUNT; i++) {
		int error;

		/* (remembered even when unanswered: the request may have reached the resource) */
		rails_voted |= 1u << i;
		error = rail_call(rails[i].res, rails[i].mv, true);
		hakios_say("bt-wcn: supply %s %u mV on: %s (%d)\n", rails[i].res, rails[i].mv, error ? "FAILED" : "ok", error);
		if (error) {
			return false;
		}
		waitms(2);
	}
	rf_added = true;
	{
		int error = hakios_rpmh_rfclk_enable(RF_CLOCK);

		hakios_say("bt-wcn: RF clock %s on: %s (%d)\n", RF_CLOCK, error ? "FAILED" : "ok", error);
		if (error) {
			return false;
		}
	}
	/* The chip's ROM boots on its own once powered: the vendor's own wait before it is spoken to is of this size. */
	waitms(200);
	return true;
}

static void
power_off(void)
{
	for (unsigned i = RAIL_COUNT; i > 0; i--) {
		unsigned r = i - 1;

		if (!(rails_voted & (1u << r))) {
			continue;
		}
		rails_voted &= ~(1u << r);
		if ((rails[r].shared && !shared_ours) || !rails[r].shared) {
			hakios_say("bt-wcn: supply %s left on (%s too)\n", rails[r].res, rails[r].shared ? "Wi-Fi's" : "the codec's (WCD937x)");
			continue;
		}
		hakios_say("bt-wcn: supply %s off: %d\n", rails[r].res, rail_call(rails[r].res, 0, false));
	}
	if (rf_added) {
		/* there is no way to take that vote back through board/sm7150_rpmh.c: a reference buffer left on, as Wi-Fi leaves it */
		hakios_say("bt-wcn: RF clock %s vote left (no helper takes it back)\n", RF_CLOCK);
		rf_added = false;
	}
}

/* ---- clocks and the engine ------------------------------------------------------------------------------------- */

static bool
wait_clear(vm_offset_t address, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		if (!(rd(address) & mask)) {
			return true;
		}
		waitus(10);
	}
	return false;
}

static bool
engine_clocked(void)
{
	return !(rd(gcc + CLOCK_HALT_0) & (1u << 31)) && !(rd(gcc + CLOCK_HALT_1) & (1u << 31)) &&
	    !(rd(gcc + CLOCK_HALT_2) & (1u << 31));
}

/* The engine's DFS table, read: whether it is on, each level's rate. Fills the arrays; returns the level that is HZ, or -1. */
static int
dfs_table(uint32_t hz, bool say)
{
	uint32_t cfg[BTW_DFS_LEVELS], m[BTW_DFS_LEVELS], n[BTW_DFS_LEVELS];

	for (int i = 0; i < BTW_DFS_LEVELS; i++) {
		cfg[i] = rd(RCG(BTW_DFS_CFG(i)));
		m[i] = rd(RCG(BTW_DFS_M(i)));
		n[i] = rd(RCG(BTW_DFS_N(i)));
		if (say) {
			hakios_say("bt-wcn: DFS level %d: cfg %#x m %#x n %#x = %u Hz\n", i, cfg[i], m[i], n[i], btw_rcg_hz(cfg[i], m[i], n[i]));
		}
	}
	return btw_dfs_find(cfg, m, n, hz);
}

/* The engine's own registers, read only while it is clocked (a read of a block whose clock is off can hang the bus) */
static bool
engine_ready(bool *looked)
{
	uint32_t revision = rd(SE(0x68));

	*looked = true;
	hakios_say("bt-wcn: GENI_FW_REVISION_RO %#x (protocol %u), QUP HW version %#x, TX FIFO %#x RX FIFO %#x, CLK_SEL %#x\n",
	    revision, (revision >> 8) & 0xff, rd(wrapper + 4), rd(SE(0xe24)), rd(SE(0xe28)), rd(SE(0x7c)));
	if (((revision >> 8) & 0xff) != 2) {
		hakios_say("bt-wcn: SE protocol is not UART (2); stopping (the firmware of the engine is not ours to load)\n");
		return false;
	}
	if ((rd(SE(0x40)) & 0x1001) || (rd(SE(0x64)) & 1) || (rd(SE(0x800)) & 0xfffffff)) {
		hakios_say("bt-wcn: SE busy, TX FIFO not empty or FIFO interface disabled; stopping\n");
		return false;
	}
	return true;
}

/* false: the engine is clocked and is not a free UART */
static bool
look(bool *looked)
{
	hakios_say("bt-wcn: GCC votes %#x, halt %#x %#x %#x; RCG cmd %#x cfg %#x m %#x n %#x d %#x\n", rd(VOTE),
	    rd(gcc + CLOCK_HALT_0), rd(gcc + CLOCK_HALT_1), rd(gcc + CLOCK_HALT_2), rd(RCG(0)), rd(RCG(4)), rd(RCG(8)), rd(RCG(12)),
	    rd(RCG(16)));
	{
		/* the source of the engine's clock (RCG parent index 6, GPLL0_OUT_EVEN, gcc-sdmmagpie.c): Fabia PLL at 0x0, enabled by bit 0 of 0x52000 */
		uint32_t mode = rd(gcc), l_val = rd(gcc + 4), user = rd(gcc + 0xc), frac = rd(gcc + 0x38);

		hakios_say("bt-wcn: GPLL0 vote %#x mode %#x L %u frac %#x user_ctl %#x: main %llu Hz, even output %llu Hz (%s; the RCG's source 6)\n",
		    rd(gcc + 0x52000), mode, l_val & 0xffff, frac, user, (unsigned long long)btw_fabia_main_hz(l_val, frac),
		    (unsigned long long)btw_fabia_even_hz(l_val, frac, user), (user & 2) ? "output enabled" : "output NOT enabled");
	}
	dfs_on = btw_dfs_enabled(rd(RCG(BTW_DFS_CMD)));
	hakios_say("bt-wcn: the engine's clock is in DFS mode: %s (RCG+0x14 = %#x)\n", dfs_on ? "yes" : "no", rd(RCG(BTW_DFS_CMD)));
	{
		int level = dfs_table(SOURCE_HZ, true);

		hakios_say("bt-wcn: DFS level at %u Hz: %d\n", SOURCE_HZ, level);
	}
	for (unsigned i = 0; i < PIN_COUNT; i++) {
		saved_pins[i] = rd(GPIO_CFG(pins[i]));
		hakios_say("bt-wcn: gpio%u cfg %#x level %u\n", pins[i], saved_pins[i], gpio_get(pins[i]));
	}
	if (!engine_clocked()) {
		hakios_say("bt-wcn: the serial engine's clocks are off: its registers are read once they are on, not before\n");
		return true;
	}
	return engine_ready(looked);
}

static bool
clocks_on(void)
{
	source_hz = SOURCE_HZ;          /* (what this writes, or the DFS level it picks; a run before may have left another value) */
	added_votes = VOTE_BITS & ~rd(VOTE);
	wr(VOTE, rd(VOTE) | VOTE_BITS);
	for (unsigned i = 0; i < 3; i++) {
		if (!wait_clear(gcc + (i == 0 ? CLOCK_HALT_0 : i == 1 ? CLOCK_HALT_1 : CLOCK_HALT_2), 1u << 31, 1000)) {
			hakios_say("bt-wcn: GCC clock %u stays off\n", i);
			return false;
		}
	}
	if (dfs_on) {
		/* The table the boot software wrote decides the rate; direct writes to the generator are not taken. The level that
		 * is 7.3728 MHz is chosen through the engine's own CLK_SEL. */
		int level = dfs_table(SOURCE_HZ, false);

		if (level < 0) {
			hakios_say("bt-wcn: DFS on and no level of 7372800 Hz (the table is in the log above); stopping\n");
			return false;
		}
		dfs_level = level;
		hakios_say("bt-wcn: GCC clocks on, DFS level %d (7372800 Hz)\n", level);
		return true;
	}
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-wcn: RCG already busy\n");
		return false;
	}
	for (unsigned i = 0; i < 5; i++) {
		saved_rcg[i] = rd(RCG(4 * i));
	}
	rcg_changed = true;
	/* 300 MHz * 384/15625 = 7,372,800 Hz, HID=1 (undivided), dual-edge MND: Linux's F(7372800, GPLL0_OUT_EVEN, 1, 384, 15625) */
	wr(RCG(8), 384);
	wr(RCG(12), (~(15625u - 384)) & 0xffff);
	wr(RCG(16), (~15625u) & 0xffff);
	wr(RCG(4), 1 | (6 << 8) | (2 << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-wcn: RCG update timed out\n");
		return false;
	}
	hakios_say("bt-wcn: GCC clocks on, RCG cfg %#x m %#x n %#x: %u Hz\n", rd(RCG(4)), rd(RCG(8)), rd(RCG(12)),
	    btw_rcg_hz(rd(RCG(4)), rd(RCG(8)), rd(RCG(12))));
	return true;
}

/* The engine's root clock generator changed to the table's entry S (btw_source_at: 300 or 600 MHz x M/N), so that a higher baud has a divider: the registers as
 * clocks_on() writes them (M, ~(N - M), ~N, the configuration word, the update bit). With the engine's receiver stopped (the caller's), not in DFS mode (the
 * table decides the rate there); cleanup puts the five registers back as the run found them. */
static bool
set_source(const struct btw_source *s)
{
	if (s->hz == source_hz) {
		return true;
	}
	if (dfs_on) {
		hakios_say("bt-wcn: the engine's clock is in DFS mode: its rate cannot be moved to %u Hz\n", s->hz);
		return false;
	}
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-wcn: RCG busy: not moved to %u Hz\n", s->hz);
		return false;
	}
	rcg_changed = true;
	wr(RCG(8), s->m);
	wr(RCG(12), (~((uint32_t)s->n - s->m)) & 0xffff);
	wr(RCG(16), (~(uint32_t)s->n) & 0xffff);
	wr(RCG(4), s->hid | ((uint32_t)s->parent << 8) | (2u << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-wcn: RCG update to %u Hz timed out\n", s->hz);
		return false;
	}
	hakios_say("bt-wcn: the engine's clock moved: parent %u, m %u n %u = %u Hz (cfg %#x)\n", s->parent, s->m, s->n, btw_rcg_hz(rd(RCG(4)), rd(RCG(8)), rd(RCG(12))), rd(RCG(4)));
	source_hz = s->hz;
	return true;
}

/* ---- the UART ---------------------------------------------------------------------------------------------------- */

/* The engine set up for BAUD (8N1) with SAMPLING clocks to a bit, hardware flow control on or off (CTS ignored), its receiver
 * started. The divider is source_hz / (BAUD x SAMPLING), 12 bits at the most: 2400 baud takes 192 (sampling 16) or 96 (32) of the
 * 7.3728 MHz source, 115200 takes 4 or 2. */
static bool
uart_init(unsigned sampling, bool flow, unsigned baud)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;
	unsigned div = btw_uart_divider(source_hz, baud, sampling);

	if (div == 0) {
		hakios_say("bt-wcn: no divider of %u Hz gives %u baud with sampling %u (12 bits at the most)\n", source_hz, baud, sampling);
		return false;
	}
	if (depth < 4 || ((rd(SE(0xe24)) >> 24) & 0x3f) != 32) {
		hakios_say("bt-wcn: unsupported TX FIFO geometry %#x\n", rd(SE(0xe24)));
		return false;
	}
	uint32_t rx_depth = (rd(SE(0xe28)) >> 16) & 0x3f;

	if (rx_depth < 4) {
		hakios_say("bt-wcn: unsupported RX FIFO geometry\n");
		return false;
	}
	for (unsigned i = 0; i < PIN_COUNT; i++) {
		gpio_configure(pins[i], PIN_FUNCTION, pulls[i], 2, false);
	}
	uart_changed = true;
	pins_changed = true;
	cur_sampling = sampling;
	wr(SE(0xe18), 0);                 /* GSI events off, FIFO mode */
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x648), 0xffffffff);
	wr(SE(0xc44), 0xffffffff);
	wr(SE(0xd44), 0xffffffff);
	wr(SE(0x28), rd(SE(0x28)) | 0x7f);
	wr(SE(0xe30), rd(SE(0xe30)) | 0xf);
	wr(SE(0x24), 0x7f);
	wr(SE(0x20), 1);
	wr(SE(0x258), rd(SE(0x258)) & ~1u);
	wr(SE(0x810), rx_depth - 3);
	wr(SE(0x814), rx_depth - 2);
	wr(SE(0x80c), 0);                 /* TX watermark */
	wr(SE(0xe1c), 0xf);
	wr(SE(0x614), 0x7fc0007f);
	wr(SE(0x644), 0x7fc0007f);
	wr(SE(0x22c), 0);
	wr(SE(0x25c), flow ? 0 : 2);      /* UART_CTS_MASK clear: hardware flow control; set: CTS ignored */
	wr(SE(0x268), 8);
	wr(SE(0x26c), 0);
	wr(SE(0x280), 0);
	wr(SE(0x28c), 8);
	wr(SE(0x294), 160);
	wr(SE(0x2a4), 0);
	wr(SE(0x2a8), 0);
	wr(SE(0x2ac), rfr_hold ? (1u << 31) | (1u << 1) : 0);   /* manual RFR, not ready, while a baud change is made */
	/* Linux's packing for a UART (msm_geni_serial.c: se_get_packing_config(8, 4, false)): start bits 0, 8, 16, 24 counting up, eight bits
	 * each, stop on the fourth -- 0x4380e and 0xc3e0e. (The 0x7b8ee/0xfbeee written here before started at bit 7: every character
	 * shifted by seven bits both ways, the loopback's bytes never the same, the chip sent 06 18 00 00 for HCI_Reset and the first byte
	 * read back only ever 0x00 or 0x80.) */
	{
		uint32_t packing[2];

		btw_geni_packing(8, 4, false, packing);
		wr(SE(0x260), packing[0]);
		wr(SE(0x264), packing[1]);
		wr(SE(0x284), packing[0]);
		wr(SE(0x288), packing[1]);
	}
	wr(SE(0x254), 0);
	wr(SE(0x7c), (uint32_t)dfs_level);        /* GENI_CLK_SEL: the DFS level (0 when the clock is not in DFS mode) */
	wr(SE(0x48), (div << 4) | 1);
	wr(SE(0x4c), (div << 4) | 1);
	wr(SE(0x630), START);             /* UART_START_READ, once for both commands */
	hakios_say("bt-wcn: UART %u 8N1, %s, sampling %u divider %u (%u baud), RX started\n", baud, flow ? "CTS/RTS" : "no flow control",
	    sampling, div, btw_uart_baud(source_hz, div, sampling));
	return true;
}

/* A transmit that went wrong part way: the engine's command cancelled, or aborted when it will not cancel, so that the next
 * starts on an engine at rest. false. */
static bool
transmit_failed(void)
{
	wr(SE(0x604), 1u << 2);                 /* M_GENI_CMD_CTRL: cancel */
	for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_CANCELLED); i++) {
		waitus(10);
	}
	if (!(rd(SE(0x610)) & M_CANCELLED)) {
		wr(SE(0x604), 1u << 1);         /* abort */
		for (unsigned i = 0; i < 100 && !(rd(SE(0x610)) & M_ABORTED); i++) {
			waitus(10);
		}
	}
	wr(SE(0x618), 0xffffffff);
	return false;
}

static unsigned tx_wait_ms = 100;               /* how long a transmit waits for the FIFO and the engine: more for the firmware's segments (the chip may hold RTS) */

static bool
transmit(const uint8_t *bytes, unsigned length)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;  /* (at least four words: uart_init() refused fewer) */

	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), length);
	wr(SE(0x600), START);
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (unsigned tries = 0; (rd(SE(0x800)) & 0xfffffff) >= depth; tries++) {
			if (tries >= tx_wait_ms * 10) {
				hakios_say("bt-wcn: TX FIFO stays full\n");
				return transmit_failed();
			}
			waitus(100);
		}
		wr(SE(0x700), word);
	}
	/* (at 115200 baud a byte takes 87 us: the longest packet's last word leaves in about 90 ms) */
	for (unsigned i = 0; i < tx_wait_ms * 10 + length; i++) {
		uint32_t status = rd(SE(0x610));

		if (status & M_ERRORS) {
			hakios_say("bt-wcn: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_DONE) {
			wr(SE(0x618), status);
			return true;
		}
		waitus(100);
	}
	hakios_say("bt-wcn: TX timed out\n");
	return transmit_failed();
}

static uint32_t rx_word;
static unsigned rx_left;
static unsigned rx_poll_us = 100;       /* how long receive_byte sleeps between looks at the FIFO (the bridge's idle wait uses longer ones) */
/*
 * The bridge's idle wait backs off: once a first-byte wait has found nothing for 20 ms (rx_grow_after, set by bridge_receive), each
 * further look doubles the sleep to 10 ms lit / 50 ms dark; a packet, or the next call, is back at 1 ms. The controller's RTS holds
 * the chip off while the FIFO is full. boot-arg bt_idle=0 (default 1): the fixed 1 ms; bt_idle_ms=N (default 50): the dark cap.
 */
extern volatile uint32_t hakios_screen_dark;    /* backlight.c */
static uint64_t rx_grow_after;
static uint32_t bt_idle_on = 1, bt_idle_dark_ms = 50;

/*
 * The idle wait on the engine's interrupt (boot-arg bt_wcn_irq, default 1; 0 keeps the sleeps above). The engine's own SPI (the vendor
 * DT's qupv3_se3_4uart: interrupts-extended = <&pdc GIC_SPI 604 0>, the second entry TLMM 41 its RX wake) is attached at the handover. It is
 * enabled (S_IRQ_EN: RX_FIFO_LAST, which the stale timer raises after the last byte of a burst, and RX_FIFO_WATERMARK) only while
 * a first-byte wait sleeps; the handler switches it off again and wakes the waiter, so the level line never storms. The status is cleared before
 * the enable and the FIFO looked at after the wait is set up: no byte is lost between. The wait ends on the interrupt, on bt_host's kick
 * (a packet of bluetoothd's to send), or at RX_SAFETY_US (1 s): the caller's short deadline (5 ms while busy, board/bt_host.c) no longer
 * cuts it short, since each such wakeup found nothing. The Linux way: qcom_geni_serial's RX handler wakes the reader, and the
 * reader sleeps with no timer of its own. bt_rx_poll=1 restores the caller-deadline end.
 */
#define BT_IRQ_SPI              604u            /* GIC SPI (intid 636) */
#define BT_IRQ_BITS             ((1u << 26) | (1u << 27))
/*
 * SE_IRQ_EN (0xe1c): which of the engine's sources reach its line -- bit 0 DMA RX, 1 DMA TX, 2 the main sequencer (M), 3 the secondary
 * (S, the receiver). uart_init() routes all four (0xf), with M_IRQ_EN 0x7fc0007f: every transmit's M_CMD_DONE would then raise the
 * level line, which this handler does not clear (transmit() polls and clears it), and the line would storm (review, 2026-12-13).
 * Only S is routed while the interrupt is attached; the status registers latch whatever the routing (transmit()'s polling is unchanged).
 */
#define BT_IRQ_ROUTE_S          0x8u
extern void (*bt_host_kick)(void);
extern volatile uint32_t bt_host_kicked;
extern uint32_t bt_host_idle_ms;
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
static bool irq_on, irq_wait;                   /* attached; the first-byte wait may sleep on it */
static uint32_t irq_hits, irq_waits, irq_timeouts, irq_kicks;
static uint64_t irq_said_us;
static int irq_event;
/*
 * Boot-arg bt_rx_poll=1 (default 0) keeps the interrupt wait as it was before 2026-12-18: ended by the caller's deadline as well (5 ms
 * while the link is busy, 100 ms idle, from board/bt_host.c), 200 or 10 wakes a second that mostly find nothing. Default: only the
 * interrupt, a kick or RX_SAFETY_US end it. (bt_wcn_irq=0 is the older poll without the interrupt.)
 */
static uint32_t bt_rx_poll;
/*
 * The interrupt path's backstop. The wait ends on the UART's interrupt (a byte in the FIFO, or the stale timer after the last byte
 * of a burst), on bt_host's kick (a packet of bluetoothd's to send), or here, at one second, whichever comes first. The caller's
 * own deadline (bt_host asks for 5 ms while busy, 100 ms when idle) no longer ends the wait early: a deadline shorter than this is a
 * wakeup that finds nothing, which is what the interrupt replaces. A lost interrupt is found within a second, not a poll interval.
 */
#define RX_SAFETY_US            1000000ull


static void
rx_irq_handler(__unused void *context, __unused uint32_t intid)
{
	wr(SE(0x644), 0);
	wr(SE(0xe1c), BT_IRQ_ROUTE_S);  /* (one shot even after a uart_init() of a baud change: M and DMA off the line again) */
	wr(SE(0x648), BT_IRQ_BITS);
	(void)OSIncrementAtomic((volatile SInt32 *)&irq_hits);
	thread_wakeup((event_t)&irq_event);
}

static void
rx_kick(void)
{
	thread_wakeup((event_t)&irq_event);
}

/* sleep until a byte comes (its interrupt) or DEADLINE or a kick */
static void
rx_irq_block(uint64_t deadline)
{
	uint64_t now = now_us();
	if (now >= deadline) {
		return;
	}
	/* (the later of the caller's deadline and the safety backstop: see RX_SAFETY_US) */
	uint64_t until = bt_rx_poll != 0 || deadline > now + RX_SAFETY_US ? deadline : now + RX_SAFETY_US;

	irq_waits++;
	wr(SE(0xe1c), BT_IRQ_ROUTE_S);
	wr(SE(0x648), BT_IRQ_BITS);
	assert_wait_timeout((event_t)&irq_event, THREAD_UNINT, (uint32_t)(until - now), NSEC_PER_USEC);
	wr(SE(0x644), BT_IRQ_BITS);
	if ((rd(SE(0x804)) & 0x1ffffff) || bt_host_kicked) {
		wr(SE(0x644), 0);
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) {
		irq_timeouts++;
	}
	wr(SE(0x644), 0);
	if (bt_host_kicked) {
		irq_kicks++;
	}
	now = now_us();
	if (now - irq_said_us >= 5000000ull) {
		irq_said_us = now;
		hakios_say("bt-wcn: irq: SPI %u %u interrupts taken, %u waits, %u backstop timeouts, %u kicks\n", BT_IRQ_SPI, irq_hits, irq_waits,
		    irq_timeouts, irq_kicks);
	}
}

/* A byte from the controller: one the FIFO's last word still holds, else one that comes before DEADLINE (a clock in
 * microseconds; the tries left are a backstop for a clock that does not move). */
static bool
receive_byte(uint8_t *byte, uint64_t deadline)
{
	static unsigned said, errors_said;

	for (unsigned tries = 0; tries < 1000000; tries++) {
		uint32_t irq;

		if (rx_left) {
			*byte = (uint8_t)rx_word;
			rx_word >>= 8;
			rx_left--;
			return true;
		}
		irq = rd(SE(0x640));
		if (irq) {
			wr(SE(0x648), irq);
			if (irq & S_ERRORS) {
				/* (said 16 times at most: a line that keeps erring after the handover would fill the log for good) */
				if (errors_said++ < 16) {
					hakios_say("bt-wcn: RX error %#x\n", irq);
				}
				return false;
			}
		}
		uint32_t status = rd(SE(0x804)), words = status & 0x1ffffff;

		if (words) {
			rx_left = 4;
			if (words == 1 && (status & (1u << 31))) {
				unsigned valid = (status >> 28) & 7;

				if (valid > 4) {
					(void)rd(SE(0x780));
					rx_left = 0;
					if (said++ < 4) {
						hakios_say("bt-wcn: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n", valid);
					}
					continue;
				}
				rx_left = valid ? valid : 4;
			}
			rx_word = rd(SE(0x780));
			continue;
		}
		if (now_us() >= deadline) {
			return false;
		}
		if (rx_grow_after != 0 && now_us() >= rx_grow_after) {
			unsigned cap = (hakios_screen_dark != 0 ? bt_idle_dark_ms : 10) * 1000;

			rx_poll_us = rx_poll_us * 2 > cap ? (rx_poll_us > cap ? rx_poll_us : cap) : rx_poll_us * 2;
		}
		if (irq_wait && irq_on) {
			if (bt_host_kicked) {
				return false;           /* (bluetoothd's packet waits for carry: rx_irq_block() would return at once, a spin to the deadline) */
			}
			rx_irq_block(deadline);
			continue;
		}
		waitus(rx_poll_us);
	}
	return false;
}

static void
uart_state(const char *when)
{
	hakios_say("bt-wcn: %s: M_IRQ %#x S_IRQ %#x TX FIFO %#x RX FIFO %#x status %#x; lines CTS %u RFR %u TX %u RX %u\n", when,
	    rd(SE(0x610)), rd(SE(0x640)), rd(SE(0x800)), rd(SE(0x804)), rd(SE(0x40)), gpio_get(pins[0]), gpio_get(pins[1]),
	    gpio_get(pins[2]), gpio_get(pins[3]));
}

static void
uart_stop_rx(void)
{
	wr(SE(0x634), 1u << 2);         /* S_CMD_CTRL: cancel */
	waitus(2000);
	for (unsigned i = 0; i < 64 && (rd(SE(0x804)) & 0x1ffffff); i++) {
		(void)rd(SE(0x780));
	}
	wr(SE(0x648), 0xffffffff);
	rx_word = 0;
	rx_left = 0;
}

/* The engine's own loopback (TX to RX, RFR to CTS): whether sending and receiving work at all. */
static void
uart_loopback(void)
{
	static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
	uint8_t back[sizeof(probe)];
	unsigned got = 0;

	wr(SE(0x22c), 3);
	waitus(1000);
	if (transmit(probe, sizeof(probe))) {
		uint64_t deadline = now_us() + 100000;

		while (got < sizeof(probe) && receive_byte(&back[got], deadline)) {
			got++;
		}
	}
	wr(SE(0x22c), 0);
	{
		bool same = got == sizeof(probe) && !memcmp(back, probe, sizeof(probe));
		char text[sizeof(probe) * 3 + 1];
		unsigned at = 0;

		text[0] = 0;
		for (unsigned i = 0; i < got && at + 4 <= sizeof(text); i++) {
			at += (unsigned)snprintf(text + at, sizeof(text) - at, " %02x", back[i]);
		}
		hakios_say("bt-wcn: loopback: %u of %u bytes back%s%s%s\n", got, (unsigned)sizeof(probe), same ? ", the same" : "",
		    same ? "" : " -- NOT the bytes sent (55 a5 0f f0 3c):", same ? "" : text);
	}
	uart_stop_rx();
	wr(SE(0x630), START);
}

/* ---- the baud probe (boot-arg bt_wcn_probe=1): what the engine really does, what the chip really sends ------------------------- */

#define PROBE_SHORT     16              /* bytes of the short transfer (the difference method) */
#define PROBE_LONG      64              /* bytes of the one that is measured: the TX FIFO's 16 words */
#define PROBE_EDGES     256
#define PROBE_WORDS     64
#define PROBE_LISTEN_MS 300
#define PROBE_WINDOW_NS 5000000u        /* the line's picture: the first 5 ms ... */
#define PROBE_STEP_NS   20000u          /* ... a step every 20 us */
#define PROBE_STEPS     (PROBE_WINDOW_NS / PROBE_STEP_NS)

static uint64_t
ticks_ns(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns;
}

/* The TX pin held high as a plain output, so that the engine's loopback cannot put a bit on the chip's RX line; or given back to the engine. */
static void
probe_park_tx(bool parked)
{
	if (parked) {
		gpio_output(pins[2], true, PULL_UP, 2);
	} else {
		gpio_configure(pins[2], PIN_FUNCTION, pulls[2], 2, false);
	}
}

/* LENGTH bytes sent with the engine's status spun on (no sleeping: a sleep's slack would be in the time): T0 the clock when the command was
 * started, T1 when the engine said it was done (mach_absolute_time). BAUD is only what the time-out is made from. */
static bool
probe_send(const uint8_t *bytes, unsigned length, unsigned baud, uint64_t *t0, uint64_t *t1)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;
	uint64_t limit = now_us() + 4ull * length * 10 * 1000000 / (baud ? baud : 1) + 50000;    /* 4x: room for an engine at half the speed */

	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), length);
	*t0 = mach_absolute_time();
	wr(SE(0x600), START);
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		while ((rd(SE(0x800)) & 0xfffffff) >= depth) {
			if (now_us() > limit) {
				hakios_say("bt-wcn: probe: TX FIFO stays full\n");
				return transmit_failed();
			}
		}
		wr(SE(0x700), word);
	}
	for (;;) {
		uint32_t status = rd(SE(0x610));

		if (status & M_ERRORS) {
			hakios_say("bt-wcn: probe: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_DONE) {
			*t1 = mach_absolute_time();
			wr(SE(0x618), status);
			return true;
		}
		if (now_us() > limit) {
			hakios_say("bt-wcn: probe: TX timed out\n");
			return transmit_failed();
		}
	}
}

/* The engine at BAUD with SAMPLING (flow control off), its loopback on and its TX pin parked: 16 bytes, then 64, timed from the first write to the
 * engine's done. The real TX baud: 64 bytes' time alone (what the log says "measured"), and the two transfers' difference (no fixed delay in it).
 * Returns the measured baud, 0 when the engine failed. */
static uint32_t
probe_measure(unsigned sampling, unsigned baud, uint32_t *difference)
{
	uint8_t pattern[PROBE_LONG], back[PROBE_SHORT + PROBE_LONG];
	uint64_t a0 = 0, a1 = 0, b0 = 0, b1 = 0, short_ns, long_ns;
	unsigned got = 0, div = btw_uart_divider(source_hz, baud, sampling);
	uint32_t measured;
	bool ok;

	*difference = 0;
	for (unsigned i = 0; i < sizeof(pattern); i++) {
		pattern[i] = (uint8_t)(i * 37 + 0x55);
	}
	uart_stop_rx();
	if (!uart_init(sampling, false, baud)) {
		return 0;
	}
	probe_park_tx(true);
	wr(SE(0x22c), 3);                       /* TX to RX, RFR to CTS, inside the engine */
	waitus(1000);
	ok = probe_send(pattern, PROBE_SHORT, baud, &a0, &a1) && probe_send(pattern, PROBE_LONG, baud, &b0, &b1);
	if (ok) {
		/* the last word of the loopback's bytes leaves the FIFO after the stale time (160 bit times; twice that for an engine at half the speed) */
		uint64_t deadline = now_us() + 400ull * 1000000 / baud + 5000;

		while (got < sizeof(back) && receive_byte(&back[got], deadline)) {
			got++;
		}
	}
	wr(SE(0x22c), 0);
	probe_park_tx(false);
	uart_stop_rx();
	if (!ok) {
		hakios_say("bt-wcn: probe TX at the %u baud setting (sampling %u, divider %u): the engine did not finish\n", baud, sampling, div);
		return 0;
	}
	short_ns = ticks_ns(a1) - ticks_ns(a0);
	long_ns = ticks_ns(b1) - ticks_ns(b0);
	measured = btw_measured_baud(PROBE_LONG, long_ns);
	if (long_ns > short_ns) {
		*difference = btw_measured_baud(PROBE_LONG - PROBE_SHORT, long_ns - short_ns);
	}
	hakios_say("bt-wcn: probe TX at the %u baud setting (sampling %u, divider %u): %u bytes in %u us, measured %u baud (expected %u); %u bytes in %u us, "
	    "difference %u baud; loopback %u of %u bytes%s\n", baud, sampling, div, PROBE_LONG, (unsigned)(long_ns / 1000), measured, baud, PROBE_SHORT,
	    (unsigned)(short_ns / 1000), *difference, got, (unsigned)sizeof(back),
	    got == sizeof(back) && !memcmp(back, pattern, PROBE_SHORT) && !memcmp(back + PROBE_SHORT, pattern, PROBE_LONG) ? ", the same" : "");
	return measured;
}

static struct { uint64_t ticks; uint32_t status, word; uint8_t bytes; } probe_words[PROBE_WORDS];
static uint64_t probe_edge_ticks[PROBE_EDGES];
static uint32_t probe_edge_ns[PROBE_EDGES];

/* HCI_Reset sent (the engine's TX as it is set up, TX_BAUD only for the time-out), then for 300 ms everything the chip does: every FIFO word the engine
 * receives with the time it was read, and the RX pin's level read as fast as the bus allows -- its edges kept with their times, the first 5 ms drawn at
 * 20 us a step, the narrowest pulses taken for the chip's bit width. DETAIL: all of it; else only the bytes. */
static void
probe_reset(const char *label, unsigned tx_baud, bool detail)
{
	uint64_t t0 = 0, t1 = 0, span, end, start_ns, last = 0;
	unsigned edges = 0, edges_total = 0, words = 0, words_total = 0, bytes = 0, iterations = 0;
	uint32_t sirq = 0;
	bool level0, level;
	char line[16 * 12 + 1];

	rx_left = 0;
	wr(SE(0x648), 0xffffffff);
	if (!probe_send(reset, sizeof(reset), tx_baud, &t0, &t1)) {
		hakios_say("bt-wcn: probe %s: HCI_Reset not sent\n", label);
		return;
	}
	nanoseconds_to_absolutetime(PROBE_LISTEN_MS * 1000000ull, &span);
	end = t1 + span;
	level0 = level = gpio_get(pins[3]);
	for (iterations = 0; iterations < 50000000; iterations++) {
		uint64_t now = mach_absolute_time();
		bool l;
		uint32_t status;

		if (now >= end) {
			break;
		}
		last = now;
		l = gpio_get(pins[3]);
		if (l != level) {
			level = l;
			edges_total++;
			if (edges < PROBE_EDGES) {
				probe_edge_ticks[edges++] = now;
			}
		}
		status = rd(SE(0x804));
		if (status & 0x1ffffff) {
			uint32_t word = rd(SE(0x780));

			bytes += btw_rx_word_bytes(status);
			if (words < PROBE_WORDS) {
				probe_words[words].ticks = now;
				probe_words[words].status = status;
				probe_words[words].word = word;
				probe_words[words].bytes = (uint8_t)btw_rx_word_bytes(status);
				words++;
			}
			words_total++;
		}
		if ((iterations & 63) == 0) {
			uint32_t irq = rd(SE(0x640));

			if (irq) {
				sirq |= irq;
				wr(SE(0x648), irq);
			}
		}
	}
	start_ns = ticks_ns(t1);
	for (unsigned i = 0; i < edges; i++) {
		probe_edge_ns[i] = (uint32_t)(ticks_ns(probe_edge_ticks[i]) - start_ns);
	}
	if (detail) {
		uint32_t low = btw_narrowest_pulse(probe_edge_ns, edges, level0, 0), any = btw_narrowest_pulse(probe_edge_ns, edges, level0, -1);
		uint32_t rep = btw_repeated_pulse(probe_edge_ns, edges, level0, -1, 3);
		uint32_t low_baud = btw_pulse_baud(low), any_baud = btw_pulse_baud(any), rep_baud = btw_pulse_baud(rep);
		unsigned at = 0;

		hakios_say("bt-wcn: probe %s: HCI_Reset sent; RX line idle %u, %u edges in %u ms (a read every ~%u ns), %u FIFO words, %u bytes, S_IRQ seen %#x\n",
		    label, level0, edges_total, PROBE_LISTEN_MS, iterations ? (unsigned)((ticks_ns(last) - start_ns) / iterations) : 0, words_total, bytes, sirq);
		for (unsigned i = 0; i < edges && i < 40; i += 20) {
			char text[20 * 12 + 1];

			at = 0;
			text[0] = 0;
			for (unsigned j = i; j < edges && j < i + 20 && at + 12 <= sizeof(text); j++) {
				at += (unsigned)snprintf(text + at, sizeof(text) - at, "%c%u ", (level0 ^ ((j + 1) & 1)) ? 'H' : 'L', probe_edge_ns[j]);
			}
			hakios_say("bt-wcn: probe %s: edges (ns after TX done, H/L the level after): %s%s\n", label, text, i + 20 < edges ? "" : edges > 40 ? "..." : "");
		}
		if (edges == 0 || probe_edge_ns[0] >= PROBE_WINDOW_NS) {
			hakios_say("bt-wcn: probe %s: the first 5 ms: the line stayed %s\n", label, level0 ? "high" : "low");
		} else {
			char map[PROBE_STEPS / 4 + 2];

			for (unsigned i = 0; i < PROBE_STEPS; i += 4) {
				unsigned nibble = 0;

				for (unsigned j = 0; j < 4; j++) {
					nibble = nibble << 1 | (btw_level_at(probe_edge_ns, edges, level0, (i + j) * PROBE_STEP_NS) ? 1u : 0u);
				}
				map[i / 4] = "0123456789abcdef"[nibble];
			}
			map[PROBE_STEPS / 4] = 0;
			hakios_say("bt-wcn: probe %s: the first 5 ms, one bit per 20 us (1 high, from the left): %s\n", label, map);
		}
		if (low) {
			hakios_say("bt-wcn: probe %s: narrowest low pulse %u ns -> %u baud (%u); narrowest pulse of either level %u ns -> %u baud (%u); "
			    "narrowest width 3 or more pulses share %u ns -> %u baud (%u)\n", label, low, low_baud, btw_standard_baud(low_baud), any, any_baud,
			    btw_standard_baud(any_baud), rep, rep_baud, btw_standard_baud(rep_baud));
		} else {
			hakios_say("bt-wcn: probe %s: no complete pulse on the line\n", label);
		}
	}
	{
		unsigned at = 0, shown = 0;

		line[0] = 0;
		for (unsigned i = 0; i < words && shown < 16; i++) {
			for (unsigned j = 0; j < probe_words[i].bytes && shown < 16 && at + 16 <= sizeof(line); j++, shown++) {
				at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x@%u ", (probe_words[i].word >> (8 * j)) & 0xff,
				    (unsigned)((ticks_ns(probe_words[i].ticks) - start_ns) / 1000));
			}
		}
		hakios_say("bt-wcn: probe %s: %u bytes in %u words in %u ms%s%s%s\n", label, bytes, words_total, PROBE_LISTEN_MS, bytes ? ": " : "", line,
		    sirq ? " (S_IRQ seen)" : "");
		if (detail && words) {
			char text[6 * 40 + 1];          /* "300000us 0xb0000002 0x1040e04; ": 32 at the most */

			at = 0;
			text[0] = 0;
			for (unsigned i = 0; i < words && i < 6 && at + 40 <= sizeof(text); i++) {
				at += (unsigned)snprintf(text + at, sizeof(text) - at, "%uus %#x %#x; ", (unsigned)((ticks_ns(probe_words[i].ticks) - start_ns) / 1000),
				    probe_words[i].status, probe_words[i].word);
			}
			hakios_say("bt-wcn: probe %s: FIFO words (time, status, word): %s\n", label, text);
		}
	}
}

/* The whole probe, the UART as the bring-up has it at SAMPLING; the UART put back as it was (flow control FLOW) at the end. */
static void
probe_stage(unsigned sampling, bool flow)
{
	static const unsigned bauds[] = { 230400, 460800, 921600, 1000000, 2000000, 3000000 };
	uint32_t m115, m2400, d115, d2400, ios = rd(SE(0x908));
	unsigned eff;
	char label[48];

	hakios_say("bt-wcn: probe at sampling %u: GENI_IOS %#x (RX line %u, CTS line %u: msm_geni_serial_get_mctrl takes CTS asserted when IOS bit 1 is clear, "
	    "so %s), gpio38 %u gpio41 %u, GENI_CFG_REG80 %#x\n", sampling, ios, ios & 1, (ios >> 1) & 1, (ios & 2) ? "NOT asserted" : "asserted", gpio_get(pins[0]),
	    gpio_get(pins[3]), rd(SE(0x240)));
	m115 = probe_measure(sampling, BTW_BAUD_INIT, &d115);
	m2400 = probe_measure(sampling, BTW_BAUD_PULSE, &d2400);
	eff = btw_effective_sampling(sampling, BTW_BAUD_INIT, m115);
	hakios_say("bt-wcn: probe: real oversampling %u (assumed %u: 115200 setting measured %u, 2400 setting measured %u -> %u)%s\n", eff ? eff : sampling, sampling, m115,
	    m2400, btw_effective_sampling(sampling, BTW_BAUD_PULSE, m2400), eff ? "" : " -- not one of 8/16/32/64, the assumed one kept");
	(void)d2400;
	if (eff == 0) {
		eff = sampling;
	}
	uart_stop_rx();
	if (uart_init(sampling, false, BTW_BAUD_INIT)) {
		snprintf(label, sizeof(label), "115200 setting s%u", sampling);
		probe_reset(label, BTW_BAUD_INIT, true);
	}
	if (eff != sampling && !stopping) {
		uart_stop_rx();
		if (uart_init(eff, false, BTW_BAUD_INIT)) {
			snprintf(label, sizeof(label), "true 115200 s%u", eff);
			probe_reset(label, BTW_BAUD_INIT, true);
		}
	}
	uart_stop_rx();
	if (!stopping && uart_init(eff, false, BTW_BAUD_INIT)) {
		for (unsigned i = 0; i < sizeof(bauds) / sizeof(bauds[0]) && !stopping; i++) {
			unsigned div = btw_uart_divider(source_hz, bauds[i], eff);

			if (div == 0) {
				hakios_say("bt-wcn: probe RX %u: not reachable within 2%% (%u Hz source, sampling %u, divider 1 to 4095)\n", bauds[i], source_hz, eff);
				continue;
			}
			uart_stop_rx();
			wr(SE(0x4c), (div << 4) | 1);   /* the receiver's clock only: the transmitter stays at 115200 */
			wr(SE(0x630), START);
			snprintf(label, sizeof(label), "RX %u (divider %u, %u baud)", bauds[i], div, btw_uart_baud(source_hz, div, eff));
			probe_reset(label, BTW_BAUD_INIT, false);
		}
	}
	uart_stop_rx();
	(void)uart_init(sampling, flow, BTW_BAUD_INIT);
	hakios_say("bt-wcn: probe done; the UART back at 115200 (sampling %u, %s)\n", sampling, flow ? "CTS/RTS" : "no flow control");
}

/* ---- H4 packets ------------------------------------------------------------------------------------------------- */

/* An H4 ACL packet that started (its type byte, 0x02, was read): the controller's SoC debug log (handle 0x2edc, what logs/020117-run.log showed after the patch)
 * is read to its end and thrown away, counted, its first bytes logged once; any other ACL packet's four header bytes are logged and taken. true when it was a
 * debug packet read whole (receive_event's -2), false when not (its -1). */
#define RX_BYTE_WAIT_US 200000ull
static bool
skip_acl(void)
{
	uint8_t h[4], head[16];
	unsigned length, kept = 0, got = 0;
	char line[sizeof(head) * 3 + 1];

	for (unsigned i = 0; i < sizeof(h); i++) {
		if (!receive_byte(&h[i], now_us() + RX_BYTE_WAIT_US)) {
			hakios_say("bt-wcn: unexpected H4 packet type 0x2 (an ACL packet, %u header bytes read)\n", i);
			return false;
		}
	}
	if (!btw_debug_acl(h, &length)) {
		hakios_say("bt-wcn: unexpected H4 ACL packet, handle %#x length %u (not the debug log's 0x2edc): header taken, the rest read as it comes\n", h[0] | h[1] << 8, h[2] | h[3] << 8);
		return false;
	}
	/* (the whole packet bounded too: 500 ms plus 200 us a byte, twice a byte's time at 115200, so that a header read off noise cannot hold the reader for
	 * 2048 x 200 ms) */
	uint64_t end = now_us() + 500000ull + 200ull * length;

	while (got < length) {
		uint8_t byte;
		uint64_t t = now_us();

		if (t >= end || !receive_byte(&byte, t + RX_BYTE_WAIT_US < end ? t + RX_BYTE_WAIT_US : end)) {
			break;
		}
		if (kept < sizeof(head)) {
			head[kept++] = byte;
		}
		got++;
	}
	if (debug_packets++ == 0) {
		for (unsigned i = 0; i < kept; i++) {
			snprintf(line + 3 * i, sizeof(line) - 3 * i, "%02x ", head[i]);
		}
		hakios_say("bt-wcn: SoC debug log: an ACL packet of handle %#x, %u bytes (%u read), taken and thrown away as Linux's QCA_DEBUG_HANDLE does; its first bytes: %s\n",
		    h[0] | h[1] << 8, length, got, kept ? line : "none");
	}
	debug_bytes += 5 + got;
	if (got < length) {
		hakios_say("bt-wcn: SoC debug log packet cut short: %u of %u bytes\n", got, length);
	}
	return true;
}

/* One H4 event from the controller by DEADLINE into EVENT (258 bytes): its length; 0 when none came in time; -1 when what
 * came is not an event; -2 when it was a debug log packet, read and thrown away (the caller looks again, within its time). Logged when SAID (16 bytes to a line). */
static int
receive_event(uint8_t *event, uint64_t deadline, bool said)
{
	unsigned length = 3;

	for (unsigned i = 0; i < length; i++) {
		if (!receive_byte(&event[i], i == 0 ? deadline : now_us() + 200000 > deadline ? now_us() + 200000 : deadline)) {
			return 0;
		}
		if (i == 0 && event[0] == 2) {
			return skip_acl() ? -2 : -1;
		}
		if (i == 0 && event[0] != 4) {
			hakios_say("bt-wcn: unexpected H4 packet type %#x\n", event[0]);
			return -1;
		}
		if (i == 2) {
			length += event[2];
		}
	}
	for (unsigned i = 0; said && i < length; i += 16) {
		char line[16 * 3 + 1];
		unsigned at = 0;

		for (unsigned j = i; j < length && j < i + 16; j++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", event[j]);
		}
		hakios_say("bt-wcn: H4 event +%u: %s\n", i, line);
	}
	return (int)length;
}

/*
 * The answer to the command OPCODE: its status (0 is success), or -1 when none came in MS milliseconds. The other events
 * between are passed over, and so is a byte that does not start an event (an in-band sleep byte 0xfc/0xfd/0xfe the chip may
 * still send, a lone 0x00): 32 of them at the most, within the time. When ANSWER is not NULL it takes what the answer was.
 */
static int
await(uint16_t opcode, unsigned ms, struct btw_answer *answer)
{
	static uint8_t event[258];
	uint64_t deadline = now_us() + ms * 1000ull;

	for (unsigned n = 0; n < 32 && !stopping; n++) {
		struct btw_answer a;
		int length = receive_event(event, deadline, true);

		if (length == -2) {
			if (now_us() > deadline) {
				return -1;
			}
			n--;                    /* (a debug log packet is not one of the 32) */
			continue;
		}
		if (length < 0) {
			continue;               /* (one byte taken and said: the next may start the answer) */
		}
		if (length == 0) {
			return -1;
		}
		if (btw_answer_parse(event, (unsigned)length, &a) && a.opcode == opcode) {
			if (answer != NULL) {
				*answer = a;
			}
			return a.status;
		}
	}
	return -1;
}

static bool
wait_version(struct btw_version *v)
{
	static uint8_t event[258];
	uint64_t deadline = now_us() + 500000;

	for (unsigned n = 0; n < 32; n++) {
		int length = receive_event(event, deadline, true), parsed;

		if (length == -2 && now_us() <= deadline) {
			n--;
			continue;
		}
		if (length <= 0) {
			break;
		}
		parsed = btw_version_parse(event, (unsigned)length, v);
		if (parsed > 0) {
			hakios_say("bt-wcn: product id %#x, patch version %#x, ROM version %#x, SoC id %#x\n", v->product, v->patch, v->rom,
			    v->soc_id);
			return true;
		}
		if (parsed < 0) {
			hakios_say("bt-wcn: version response too short (%d bytes)\n", length);
			return false;
		}
	}
	hakios_say("bt-wcn: getver response timed out (500 ms/event budget)\n");
	return false;
}

/* a command, and its status said: the status, or -1 */
static int
command(uint16_t opcode, const uint8_t *params, unsigned count, unsigned ms, struct btw_answer *answer)
{
	uint8_t h4[4 + 255];
	unsigned n = btw_command(h4, sizeof(h4), opcode, params, count);
	int status;

	if (n == 0 || !transmit(h4, n)) {
		hakios_say("bt-wcn: command %#x not sent\n", opcode);
		return -1;
	}
	status = await(opcode, ms, answer);
	hakios_say("bt-wcn: command %#x: %s (%d)\n", opcode, status < 0 ? "no answer" : status ? "refused" : "done", status);
	return status;
}

/* ---- the power pulses (Linux hci_qca.c qca_regulator_init) ------------------------------------------------------ */

/* One pulse byte, sent as Linux's qca_send_power_pulse() does: hci_uart_set_flow_control(hu, true) -- hardware flow control off
 * (the UART is already at the pulse's baud rate with CTS ignored) and RTS deasserted (serdev set_rts(false): the GENI UART's
 * manual RFR, UART_MANUAL_RFR_EN then UART_RFR_NOT_READY 10 us later, as msm_geni_serial does) -- the byte, waited for until
 * the engine says it is done and then two character times more for the bits still in its shifter ("wait until sent"), then
 * hci_uart_set_flow_control(hu, false): flow control on and RTS back to the hardware, before the wait after the pulse. */
static bool
send_pulse(const char *name, uint8_t byte, unsigned baud)
{
	bool ok;

	wr(SE(0x2ac), 1u << 31);                /* SE_UART_MANUAL_RFR: manual */
	waitus(10);
	wr(SE(0x2ac), (1u << 31) | (1u << 1));  /* ... and not ready */
	ok = transmit(&byte, 1);
	waitus(2u * 10u * 1000000u / baud);
	wr(SE(0x2ac), 0);                       /* RFR by the hardware again */
	wr(SE(0x25c), 0);                       /* CTS honoured again */
	hakios_say("bt-wcn: power pulse %s: byte 0x%02x at %u baud, flow control off, RTS not ready: %s\n", name, byte, baud, ok ? "sent" : "NOT sent");
	return ok;
}

/* What comes back in MS milliseconds, logged (the first 16 bytes; Linux's log of this chip has seen a single 0x00 after the ON
 * pulse), and the CTS line watched for changes in the same time. Bounded by the time and by the number of rounds. */
static unsigned
collect(const char *when, unsigned ms)
{
	uint64_t start = now_us(), deadline = start + ms * 1000ull;
	unsigned count = 0, kept = 0, changes = 0, cts = gpio_get(pins[0]);
	uint8_t got[16];
	char line[16 * 3 + 1] = "";

	for (unsigned rounds = 0; rounds < 1000 && now_us() < deadline; rounds++) {
		uint8_t byte;
		uint64_t slice = now_us() + 1000 < deadline ? now_us() + 1000 : deadline;
		unsigned level;

		if (receive_byte(&byte, slice)) {
			if (kept < sizeof(got)) {
				got[kept++] = byte;
			}
			count++;
		} else {
			uint64_t t = now_us();

			/* (an RX error returns at once: the slice still waited, so that the rounds do not run out before the time) */
			if (t < slice) {
				waitus((uint32_t)(slice - t));
			}
		}
		level = gpio_get(pins[0]);
		if (level != cts) {
			if (changes++ < 8) {
				hakios_say("bt-wcn: CTS line %u -> %u, %u us %s\n", cts, level, (unsigned)(now_us() - start), when);
			}
			cts = level;
		}
	}
	{
		/* the whole time waited whatever the rounds did: this is the chip's boot wait (bounded: MS at the most) */
		uint64_t t = now_us();

		if (t < deadline) {
			waitus((uint32_t)(deadline - t));
		}
	}
	for (unsigned i = 0; i < kept; i++) {
		snprintf(line + 3 * i, sizeof(line) - 3 * i, "%02x ", got[i]);
	}
	if (count) {
		hakios_say("bt-wcn: bytes back %s (%u ms): %u: %s%s\n", when, ms, count, line, count > kept ? "..." : "");
	} else {
		hakios_say("bt-wcn: bytes back %s (%u ms): none\n", when, ms);
	}
	return count;
}

/* What the chip's host does to power it on (qca_regulator_init): 2400 baud and the OFF byte, 115200 baud and the ON byte, the boot
 * wait, the port opened again with hardware flow control. The rails are on already. false: the UART could not be set up. */
static bool
pulse_boot(unsigned sampling)
{
	unsigned before, after_wait, after_reinit, settled;

	pulse_sampling = sampling;
	if (uart_changed) {
		uart_stop_rx();
	}
	hakios_say("bt-wcn: pulse 1/5: UART to %u baud (divider %u of %u Hz at sampling %u), flow control off\n", BTW_BAUD_PULSE,
	    btw_uart_divider(source_hz, BTW_BAUD_PULSE, sampling), source_hz, sampling);
	if (!uart_init(sampling, false, BTW_BAUD_PULSE)) {
		return false;
	}
	before = gpio_get(pins[0]);
	uart_state("before the OFF pulse");
	(void)send_pulse("OFF", BTW_PULSE_OFF, BTW_BAUD_PULSE);
	(void)collect("after the OFF pulse", BTW_PULSE_OFF_SETTLE_MS);
	hakios_say("bt-wcn: pulse 2/5: UART to %u baud, flow control off\n", BTW_BAUD_INIT);
	uart_stop_rx();
	if (!uart_init(sampling, false, BTW_BAUD_INIT)) {
		return false;
	}
	(void)send_pulse("ON", BTW_PULSE_ON, BTW_BAUD_INIT);
	hakios_say("bt-wcn: pulse 3/5: boot wait %u ms\n", BTW_PULSE_BOOT_MS);
	(void)collect("after the ON pulse", BTW_PULSE_BOOT_MS);
	after_wait = gpio_get(pins[0]);
	uart_state("after the boot wait");
	hakios_say("bt-wcn: CTS after the boot wait: %u (before the pulses: %u)\n", after_wait, before);
	hakios_say("bt-wcn: pulse 4/5: port opened again (RX stopped, engine set up again) with CTS/RTS flow control on\n");
	uart_stop_rx();
	if (!uart_init(sampling, true, BTW_BAUD_INIT)) {
		return false;
	}
	after_reinit = gpio_get(pins[0]);
	uart_state("after the re-init");
	hakios_say("bt-wcn: CTS after the re-init: %u\n", after_reinit);
	(void)collect("after the re-init", 50);
	settled = gpio_get(pins[0]);
	hakios_say("bt-wcn: pulse 5/5 done: CTS before %u, after the boot wait %u, after the re-init %u, 50 ms later %u: %s\n", before,
	    after_wait, after_reinit, settled, (after_wait != before || after_reinit != before || settled != before) ?
	    "the line moved (the chip drives it)" : "the line never moved");
	return true;
}

/* One try of the first words to the chip after the pulses: HCI_Reset, then the vendor version request. 1: HCI_Reset answered, 2: the
 * version came, 0 neither. The first with flow control on as the re-init left it, the others with CTS ignored. */
static int
first_words(void)
{
	hakios_say("bt-wcn: sending HCI_Reset (flow control on)\n");
	if (transmit(reset, sizeof(reset)) && await(BTW_OP_RESET, 500, NULL) == 0) {
		uart_state("answered");
		return 1;
	}
	uart_state("no answer");
	uart_stop_rx();
	wr(SE(0x25c), 2);
	wr(SE(0x630), START);
	hakios_say("bt-wcn: sending HCI_Reset (CTS ignored)\n");
	if (transmit(reset, sizeof(reset)) && await(BTW_OP_RESET, 500, NULL) == 0) {
		uart_state("answered");
		return 1;
	}
	uart_state("no answer");
	hakios_say("bt-wcn: sending Qualcomm EDL_PATCH_GETVER (what Linux's qca_setup asks first)\n");
	if (transmit(getver, sizeof(getver)) && wait_version(&version)) {
		have_version = true;
		uart_state("answered");
		return 2;
	}
	uart_state("no answer");
	return 0;
}

/* ---- the firmware ------------------------------------------------------------------------------------------------ */

static unsigned stray_bytes;            /* bytes the controller sent that nobody asked for, thrown away while segments went (counted) */
static uint16_t file_patch_version;     /* the patch file's own version: what the controller should say after it */

/* whatever the controller has sent that waits in the FIFO, thrown away and counted (its answers to segments it was told not to answer) */
static unsigned
drain_rx(void)
{
	uint8_t byte;
	unsigned n = 0;

	while (n < 4096 && receive_byte(&byte, 0)) {
		n++;
	}
	stray_bytes += n;
	return n;
}

/* The controller's answer to segment NUMBER: true when it took it (others passed over, 16 at the most, within MS milliseconds; SAID: logged) */
static bool
wait_segment(uint32_t number, unsigned ms, bool said)
{
	static uint8_t event[258];
	uint64_t deadline = now_us() + ms * 1000ull;

	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, said), answer;

		if (length == -2 && now_us() <= deadline) {
			n--;
			continue;
		}
		if (length < 0) {
			uart_stop_rx();                 /* not an event: what is left of the line thrown away */
			wr(SE(0x630), START);
			continue;
		}
		if (length == 0) {
			break;
		}
		if ((answer = btw_segment_answer(event, (unsigned)length)) != 0) {
			if (answer < 0) {
				hakios_say("bt-wcn: segment %u refused (status %#x): %02x %02x %02x %02x %02x %02x\n", number,
				    event[1] == 0xff ? event[5] : event[6], event[0], event[1], event[2], event[3], event[4], event[5]);
			}
			return answer > 0;
		}
	}
	hakios_say("bt-wcn: segment %u: no answer within %u ms\n", number, ms);
	return false;
}

/* DATA (SIZE bytes) sent to the controller in segments, answered as MODE says (Linux: only the last segment when the patch's download mode
 * says the controller leaves the others out, every one otherwise); the whole of it within SECONDS. The last answer may take long (the
 * controller applies what it has been given): up to 10 s, Linux's HCI_INIT_TIMEOUT. */
static bool
send_segments(const char *name, const uint8_t *data, uint32_t size, uint8_t mode, unsigned seconds)
{
	static uint8_t cmd[BT_QCA_COMMAND_MOST];
	uint32_t count = bt_qca_segments(size);
	uint64_t started = now_us(), until = started + seconds * 1000000ull;
	unsigned before = stray_bytes, quiet = 0;
	bool ok = false;

	tx_wait_ms = 2000;
	for (uint32_t i = 0; i < count; i++) {
		unsigned n = bt_qca_segment(cmd, sizeof(cmd), data, size, i);

		if (stopping || now_us() > until) {
			hakios_say("bt-wcn: %s: stopped at segment %u of %u (%s)\n", name, i, count, stopping ? "run ending" : "time");
			goto out;
		}
		if (n == 0 || !transmit(cmd, n)) {
			hakios_say("bt-wcn: segment %u of %s not sent\n", i, name);
			goto out;
		}
		if (bt_qca_answered(mode, size, i)) {
			bool last = i + 1 == count;

			if (!wait_segment(i, last ? 10000 : 2000, i < 2 || last)) {
				goto out;
			}
		} else {
			quiet++;
			(void)drain_rx();
		}
		if ((i + 1) % 100 == 0 && i + 1 < count) {
			hakios_say("bt-wcn: %s: %u of %u segments sent, %u s\n", name, i + 1, count, (unsigned)((now_us() - started) / 1000000));
		}
	}
	hakios_say("bt-wcn: %s taken (%u segments of at most %u bytes, %u of them without an answer asked, %u unrequested bytes back, %u ms)\n", name, count,
	    BT_QCA_SEGMENT, quiet, stray_bytes - before, (unsigned)((now_us() - started) / 1000));
	ok = true;
 out:
	tx_wait_ms = 100;
	return ok;
}

static uint8_t nvm_copy[16384];

static bool
download_patch(const char *name)
{
	uint64_t size = 0;
	const uint8_t *data = hakios_image_file("fw", name, &size, NULL);
	struct bt_qca_file f;
	uint32_t length;

	if (data == NULL) {
		hakios_say("bt-wcn: no /fw/%s in the RAM disks (the files go to firmware/davinci/fw/, from the phone's /vendor/bt_firmware/image; the small image takes them to /fw/)\n", name);
		return false;
	}
	length = size > 0xffffffffu ? 0 : (uint32_t)size;
	f = bt_qca_identify(data, length);
	if (f.kind != BT_QCA_PATCH) {
		hakios_say("bt-wcn: /fw/%s (%llu bytes) is not a TLV patch\n", name, (unsigned long long)size);
		return false;
	}
	file_patch_version = f.patch_version;
	hakios_say("bt-wcn: sending /fw/%s: a TLV patch, %llu bytes in %u segments (download mode %u, product %#x, ROM build %#x, patch %#x)\n",
	    name, (unsigned long long)size, bt_qca_segments(length), f.mode, f.product, f.rom_build, f.patch_version);
	if (length >= 4 + 24) {
		/* Linux's qca_tlv_check_data prints these (struct tlv_type_patch: total size, data length, format, signature, mode, reserved, product, ROM build,
		 * patch version, reserved, entry); what the file has after the total size is the signature the header's format says it carries (256 bytes of an RSA-2048
		 * one, for a "format 1, signature 2" file): sent with the rest, Linux sends the whole file */
		uint32_t total = bt_qca_le32(data + 4), body = bt_qca_le32(data + 8), entry = bt_qca_le32(data + 4 + 20);
		bool agree = body + 24 == total && total <= length - 4;

		hakios_say("bt-wcn: patch header: type %u, length %u, total size %u, data length %u, format %u, signature %u, entry %#x; %u bytes after the total size%s\n",
		    data[0], length - 4, total, body, data[4 + 8], data[4 + 9], entry, agree ? length - 4 - total : 0, agree ? " (the signature)" : " (the sizes do not agree)");
	}
	if (!send_segments(name, data, length, f.mode, 120)) {
		return false;
	}
	/* Linux: "Give the controller some time to get ready to receive the NVM" (msleep(10)); what the last answer left behind thrown away */
	waitms(10);
	{
		unsigned more = drain_rx();

		if (more) {
			hakios_say("bt-wcn: %u more bytes after the patch's last answer: thrown away\n", more);
		}
	}
	return true;
}

/* The baud the configuration file asks for in its tag 17 (the third byte of that tag's data), as the RAM disk has it: 0 when there is no file or tag, or a code
 * with no baud. Read before the patch, so that the host knows where a stock file would put the controller. */
static unsigned
nvm_file_baud(const char *name)
{
	uint64_t size = 0;
	const uint8_t *data = hakios_image_file("fw", name, &size, NULL);
	struct btw_nvm n;
	int code;

	if (data == NULL || size > sizeof(nvm_copy)) {
		return 0;
	}
	memcpy(nvm_copy, data, (size_t)size);
	n = btw_nvm_scan(nvm_copy, (uint32_t)size);
	code = n.ok ? btw_nvm_baud_code(nvm_copy, (uint32_t)size, &n) : -1;
	return code < 0 ? 0 : btw_baud_of_code((unsigned)code);
}

/* The configuration file sent: as it is (BTW_NVM_STOCK) or changed in a RAM copy for MODE, its tag 17 asking for BAUD (115200 for a first run: the code the
 * host's UART is at once the configuration is in). */
static bool
download_nvm(const char *name, int mode, unsigned baud)
{
	uint64_t size = 0;
	const uint8_t *data = hakios_image_file("fw", name, &size, NULL);
	struct btw_nvm n;
	struct btw_patched p;
	struct btw_section sections[8];
	unsigned section_count;

	if (data == NULL) {
		hakios_say("bt-wcn: no /fw/%s in the RAM disks\n", name);
		return false;
	}
	if (size > sizeof(nvm_copy)) {
		hakios_say("bt-wcn: /fw/%s is %llu bytes, more than the %u the copy holds\n", name, (unsigned long long)size, (unsigned)sizeof(nvm_copy));
		return false;
	}
	memcpy(nvm_copy, data, (size_t)size);
	n = btw_nvm_scan(nvm_copy, (uint32_t)size);
	if (!n.ok) {
		hakios_say("bt-wcn: /fw/%s (%llu bytes) is not a configuration file of a shape known\n", name, (unsigned long long)size);
		return false;
	}
	hakios_say("bt-wcn: /fw/%s: type %u, %u records; tag 17 at %d, tag 27 at %d, tag 2 at %d\n", name, n.type, n.records,
	    n.transport, n.sleep, n.address);
	section_count = btw_nvm_sections(nvm_copy, (uint32_t)size, sections, 8);
	for (unsigned i = 0; i < section_count && i < 8; i++) {
		hakios_say("bt-wcn: /fw/%s: section %u: type %u, %u bytes at %u%s\n", name, i, sections[i].type, sections[i].body, sections[i].at,
		    sections[i].type == 2 ? " (the records tags 2, 17 and 27 are read from)" : " (sent as it is)");
	}
	{
		int code = btw_nvm_baud_code(nvm_copy, (uint32_t)size, &n);

		file_baud = code < 0 ? 0 : btw_baud_of_code((unsigned)code);
	}
	p = btw_nvm_patch(nvm_copy, (uint32_t)size, &n, mode, (uint8_t)(btw_baud_code(baud) < 0 ? BTW_BAUD_115200 : btw_baud_code(baud)));
	if (p.transport) {
		hakios_say("bt-wcn: tag 17 %02x %02x %02x -> %02x %02x %02x (baud code at the third byte: the file asks for %u baud, what is sent asks for %u)\n",
		    p.transport_before[0], p.transport_before[1], p.transport_before[2], p.transport_after[0], p.transport_after[1], p.transport_after[2],
		    file_baud, btw_baud_of_code(p.transport_after[2]));
	} else {
		hakios_say("bt-wcn: no tag 17 found: the file's transport settings (baud rate) are NOT changed\n");
	}
	if (p.sleep) {
		hakios_say("bt-wcn: tag 27 (in-band sleep) %02x -> %02x\n", p.sleep_before, p.sleep_after);
	}
	hakios_say("bt-wcn: sending /fw/%s as %s, %llu bytes in %u segments\n", name, mode == BTW_NVM_STOCK ? "the file is" : "changed in RAM",
	    (unsigned long long)size, bt_qca_segments((uint32_t)size));
	return send_segments(name, nvm_copy, (uint32_t)size, BT_QCA_ANSWERS_ALL, 60);
}

/* the loader's address for this unit (/chosen mac-address-bluetooth0, as people write it); the test swaps this */
static bool
chosen_address(uint8_t out[6])
{
	DTEntry chosen;
	const void *value = NULL;
	unsigned int size = 0;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) == kSuccess && size == 6) {
		memcpy(out, value, 6);
		return true;
	}
	return false;
}
static bool (*address_source)(uint8_t *) = chosen_address;

/* Read_BD_ADDR: the address as people write it, or false */
static bool
read_address(uint8_t display[6])
{
	struct btw_answer a;
	uint8_t wire[6];

	if (command(BTW_OP_READ_BD_ADDR, NULL, 0, 500, &a) != 0 || a.count < 6) {
		return false;
	}
	memcpy(wire, a.params, 6);
	btw_wire_address(display, wire);
	return true;
}

static void
say_address(const char *what, const uint8_t display[6])
{
	char text[24];

	btw_address_text(text, sizeof(text), display);
	hakios_say("bt-wcn: %s %s\n", what, text);
}

/* The answer to an EDL write: the Command Complete or Status of OPCODE (its status), or a vendor event (Linux's qca_set_bdaddr waits for
 * HCI_EV_VENDOR, not for the Command Complete: taken as 0, the read-back decides); -1 when nothing came in MS milliseconds. */
static int
await_write(uint16_t opcode, unsigned ms)
{
	static uint8_t event[258];
	uint64_t deadline = now_us() + ms * 1000ull;

	for (unsigned n = 0; n < 32 && !stopping; n++) {
		struct btw_answer a;
		int length = receive_event(event, deadline, true);

		if (length == -2 && now_us() <= deadline) {
			n--;
			continue;
		}
		if (length <= 0) {
			return -1;
		}
		if (btw_answer_parse(event, (unsigned)length, &a) && a.opcode == opcode) {
			return a.status;
		}
		if (event[1] == 0xff) {
			return 0;
		}
	}
	return -1;
}

/* Linux's qca_disable_soc_logging (0xfc17, 0x14 0x00): the controller's debug log (ACL packets of handle 0x2edc, skipped by receive_event) off. Said, not
 * required: the answer is a Command Complete or a vendor event. */
static bool
disable_soc_logging(void)
{
	uint8_t cmd[8];
	unsigned n = btw_logging_off_command(cmd, sizeof(cmd)), before = debug_packets;
	int status;

	hakios_say("bt-wcn: SoC debug logging off (0xfc17 14 00, as Linux's qca_disable_soc_logging); %u log packets seen so far\n", before);
	if (n == 0 || !transmit(cmd, n)) {
		return false;
	}
	status = await_write(BTW_OP_QCA_LOGGING, 1500);
	hakios_say("bt-wcn: SoC debug logging command: %s (%u log packets, %u bytes skipped up to here)\n", status == 0 ? "taken" : status < 0 ? "no answer in 1500 ms" : "refused",
	    debug_packets, debug_bytes);
	return status == 0;
}

/* the UART at BAUD: the receiver stopped, the engine's clock moved to the table's entry for it (not in DFS mode), the engine set up again; false (and nothing changed
 * but possibly the clock) when no entry reaches BAUD with the sampling in use */
static bool
uart_to_baud(unsigned baud, bool flow)
{
	const struct btw_source *src = btw_source_for(baud, cur_sampling);

	if (src == NULL) {
		hakios_say("bt-wcn: %u baud is not reachable (no entry of the clock table gives it at sampling %u within 2 percent)\n", baud, cur_sampling);
		return false;
	}
	uart_stop_rx();
	if (!set_source(src) || !uart_init(cur_sampling, flow, baud)) {
		return false;
	}
	host_baud = baud;
	return true;
}

/* HCI_Reset at the baud the UART is at, answered within MS milliseconds */
static bool
reset_answered(unsigned ms)
{
	return transmit(reset, sizeof(reset)) && await(BTW_OP_RESET, ms, NULL) == 0;
}

/* RFR by the hardware again (send_pulse's and the baud change's hold ends here) */
static void
rfr_release(void)
{
	rfr_hold = false;
	wr(SE(0x2ac), 0);
}

/* The controller may be at a baud the host is not at (the baud command was taken, the host could not follow, or no answer came at either): off and on
 * again through the UART pulses (pulse_boot: 0xc0 at 2400 baud, 0xfc at 115200, as Linux's qca_power_shutdown and qca_regulator_init), with the rails left
 * as they are (power_off leaves them on whenever Wi-Fi may run, so it cannot cut the chip's power here), and no firmware yet. true when HCI_Reset is answered at 115200. */
static bool
baud_cycle(void)
{
	hakios_say("bt-wcn: the controller off and on again, to be at %u baud\n", BTW_BAUD_INIT);
	uart_stop_rx();
	host_baud = BTW_BAUD_INIT;
	if ((!dfs_on && !set_source(btw_source_at(0))) || !pulse_boot(cur_sampling)) {     /* (in DFS mode the table decides the rate, as the power-down does) */
		return false;
	}
	return reset_answered(1500);
}

/* Linux's wcn399x order (qca_set_speed(QCA_OPER_SPEED) before qca_uart_setup, btqca.c qca_set_baudrate): the vendor command 0xfc48 with the baud's code, at the baud
 * the chip is at; the controller changes at once and its host follows (10 ms for a wcn399x); what the controller answers comes at the new baud. The chip answers the
 * command at the old baud first (04 0e 04 01 00 00 00) and must get all of it out: with RFR held "not ready" from the command on, that answer was cut after 5 or 6
 * bytes and the chip then answered at no baud (davinci 2026-12-23, 230400 to 3200000; whole only once, at 921600). So RFR is held only while the host itself moves. Checked here with an
 * HCI_Reset at the new baud; when that is not answered the UART goes back to 115200 and the same is asked there, and when that is not answered either the chip is
 * off and on again through the pulses (baud_cycle). 1: the controller answers at BAUD; 0: it answers at 115200; -1: it answers at neither. */
static int
baud_up(unsigned baud)
{
	uint8_t cmd[8];
	int code = btw_baud_code(baud);
	unsigned n;

	if (code < 0 || btw_source_for(baud, cur_sampling) == NULL || (dfs_on && btw_source_for(baud, cur_sampling)->hz != source_hz)) {
		/* (in DFS mode the clock cannot be moved: asked before the controller is, so that it is not left at a baud the host cannot follow) */
		hakios_say("bt-wcn: bt_wcn_baud=%u: no code for it or not reachable here: the controller stays at %u baud\n", baud, host_baud);
		return 0;
	}
	n = btw_baud_command(cmd, sizeof(cmd), (unsigned)code);
	hakios_say("bt-wcn: baud %u -> %u: vendor command 0xfc48, code %#x, then the UART to %u baud on a %u Hz source\n", host_baud, baud, code, baud, btw_source_for(baud, cur_sampling)->hz);
	if (!transmit(cmd, n)) {
		return -1;
	}
	(void)collect("at the old baud after the baud command", 20);
	rfr_hold = true;
	wr(SE(0x2ac), (1u << 31) | (1u << 1));
	if (uart_to_baud(baud, true)) {
		rfr_release();
		(void)collect("at the new baud after the baud command", 30);
		if (reset_answered(1500)) {
			hakios_say("bt-wcn: the controller answers at %u baud\n", baud);
			return 1;
		}
		hakios_say("bt-wcn: no answer at %u baud: the UART back to %u\n", baud, BTW_BAUD_INIT);
	} else {
		rfr_release();
		hakios_say("bt-wcn: the UART did not follow to %u baud\n", baud);
	}
	if (uart_to_baud(BTW_BAUD_INIT, true) && reset_answered(1500)) {
		hakios_say("bt-wcn: the controller did not move: it answers at %u baud\n", BTW_BAUD_INIT);
		return 0;
	}
	return baud_cycle() ? 0 : -1;
}

/* HCI_Reset after the firmware, at the baud the host is at (Linux: qca_send_reset, HCI_INIT_TIMEOUT 10 s). When it is not answered the controller may have moved to
 * the baud its configuration says (the stock file's 3.2 Mbaud, or what bt_wcn_baud asked and the controller did at the reset), or to a baud the first answer's
 * silence cannot tell: the host listens, and asks again, at FILE (when the file has one and it is reachable), 115200 and 230400. What came in each is logged; the
 * UART stays at the baud that answers. */
static bool
reset_after_firmware(void)
{
	unsigned tries[3], count = 0, first = host_baud;

	if (reset_answered(10000)) {
		return true;
	}
	hakios_say("bt-wcn: no answer at %u baud after the configuration%s\n", first, first == BTW_BAUD_INIT ?
	    (file_baud > BTW_BAUD_INIT ? ": the stock file asks for another baud" : ": the file's baud setting was not found or was not the one changed") : "");
	for (unsigned k = 0; k < 3; k++) {
		unsigned b = k == 0 ? file_baud : k == 1 ? BTW_BAUD_INIT : 230400;
		bool seen = b == 0 || b == first;

		for (unsigned i = 0; i < count; i++) {
			seen |= tries[i] == b;
		}
		if (!seen) {
			tries[count++] = b;
		}
	}
	for (unsigned i = 0; i < count && !stopping; i++) {
		if (!uart_to_baud(tries[i], true)) {
			continue;
		}
		hakios_say("bt-wcn: listening at %u baud\n", tries[i]);
		(void)collect("at that baud before any command", 150);
		if (reset_answered(1500)) {
			hakios_say("bt-wcn: HCI_Reset answered at %u baud (not at %u): the host goes on at that baud\n", tries[i], first);
			return true;
		}
	}
	if (count && !stopping) {
		(void)uart_to_baud(first, true);
	}
	return false;
}

/* the address: read, written (the loader's), read back, then once more after an HCI_Reset (Linux's core resets after set_bdaddr); says what each gave */
static void
address_stage(void)
{
	uint8_t want[6], now[6], h4[16];
	unsigned n;
	int status;

	if (read_address(now)) {
		say_address("address the controller has:", now);
	}
	if (!address_source(want) || !btw_address_usable(want)) {
		hakios_say("bt-wcn: no usable address in /chosen mac-address-bluetooth0: the controller keeps its own\n");
		return;
	}
	say_address("address to give it:", want);
	n = btw_write_address(h4, sizeof(h4), want);
	if (n == 0 || !transmit(h4, n)) {
		hakios_say("bt-wcn: the address command (0xfc14) was not sent\n");
		return;
	}
	status = await_write(BTW_OP_QCA_WRITE_BDADDR, 500);
	if (status > 0) {
		hakios_say("bt-wcn: the address command (0xfc14) was refused (status %#x)\n", status);
		return;
	}
	if (status < 0) {
		hakios_say("bt-wcn: no answer to the address command (0xfc14) in 500 ms: the read-back says whether it took\n");
	}
	if (read_address(now)) {
		say_address("address read back:", now);
		{
			uint8_t reversed[6];

			btw_wire_address(reversed, want);
			hakios_say("bt-wcn: the address %s\n", memcmp(now, want, 6) == 0 ? "is the one given" : memcmp(now, reversed, 6) == 0 ?
			    "is the one given BYTE-REVERSED (this chip takes 0xfc14's address low byte first, not as Linux's qca_set_bdaddr sends it)" :
			    "is not the one given (a reset may apply it)");
		}
		if (transmit(reset, sizeof(reset)) && await(BTW_OP_RESET, 1500, NULL) == 0 && read_address(now)) {
			say_address("address after an HCI_Reset:", now);
			hakios_say("bt-wcn: the address %s an HCI_Reset\n", memcmp(now, want, 6) == 0 ? "stays through" : "does NOT stay through");
		}
	}
}

/* ---- the scan: what the chip hears, proof that the radio runs ------------------------------------------------------ */

#define SCAN_SEEN 32

static struct { uint8_t address[6]; unsigned count; int8_t best; } seen[SCAN_SEEN];
static unsigned seen_count, scan_events, scan_said;

static void
heard(const char *kind, const struct btw_heard *h)
{
	unsigned i;

	scan_events++;
	for (i = 0; i < seen_count; i++) {
		if (!memcmp(seen[i].address, h->address, 6)) {
			break;
		}
	}
	if (i == seen_count) {
		if (seen_count == SCAN_SEEN) {
			return;
		}
		memcpy(seen[i].address, h->address, 6);
		seen[i].count = 0;
		seen[i].best = -128;
		seen_count++;
		if (scan_said++ < 40) {
			char text[24];

			btw_address_text(text, sizeof(text), h->address);
			hakios_say("bt-wcn: heard %s %s rssi %d%s%s\n", kind, text, h->rssi, h->name[0] ? " name " : "", (const char *)h->name);
		}
	}
	seen[i].count++;
	if (h->rssi != 127 && h->rssi > seen[i].best) {
		seen[i].best = h->rssi;
	}
}

/* listen for SECONDS (a deadline), taking LE reports and inquiry results; true when the inquiry's end was seen */
static bool
listen(unsigned seconds)
{
	static uint8_t event[258];
	struct btw_heard h[8];
	uint64_t deadline = now_us() + seconds * 1000000ull;
	bool inquiry_done = false;

	while (now_us() < deadline && !stopping) {
		int length = receive_event(event, now_us() + 200000 < deadline ? now_us() + 200000 : deadline, false);

		if (length == -2) {
			continue;
		}
		if (length < 0) {
			uart_stop_rx();                 /* not an event: what is left of the line thrown away */
			wr(SE(0x630), START);
			continue;
		}
		if (length == 0) {
			continue;
		}
		if (event[1] == 0x3e) {
			unsigned n = btw_le_reports(event, (unsigned)length, h, 8);

			for (unsigned i = 0; i < n; i++) {
				heard("LE", &h[i]);
			}
		} else if (event[1] == 0x02 || event[1] == 0x22 || event[1] == 0x2f) {
			unsigned n = btw_inquiry_results(event, (unsigned)length, h, 8);

			for (unsigned i = 0; i < n; i++) {
				heard("classic", &h[i]);
			}
		} else if (event[1] == 0x01) {
			inquiry_done = true;
			hakios_say("bt-wcn: inquiry complete\n");
			return true;
		}
	}
	return inquiry_done;
}

static void
scan_stage(unsigned seconds)
{
	static uint8_t cmd[20];
	unsigned n;
	const uint8_t mode2[] = { 2 };
	unsigned inquiry = seconds > 10 ? 10 : seconds;

	hakios_say("bt-wcn: scan for %u s (LE active scan, then a classic inquiry of up to %u s)\n", seconds, inquiry);
	n = btw_event_mask(cmd, sizeof(cmd));
	if (n == 0 || !transmit(cmd, n) || await(BTW_OP_SET_EVENT_MASK, 500, NULL) != 0) {
		hakios_say("bt-wcn: Set_Event_Mask not taken: no LE events will come\n");
	}
	n = btw_le_scan_params(cmd, sizeof(cmd));
	if (n && transmit(cmd, n) && await(BTW_OP_LE_SCAN_PARAMS, 500, NULL) == 0) {
		n = btw_le_scan_enable(cmd, sizeof(cmd), true);
		if (n && transmit(cmd, n) && await(BTW_OP_LE_SCAN_ENABLE, 500, NULL) == 0) {
			hakios_say("bt-wcn: LE scan on\n");
			(void)listen(seconds);
			n = btw_le_scan_enable(cmd, sizeof(cmd), false);
			if (n) {
				(void)transmit(cmd, n);
				(void)await(BTW_OP_LE_SCAN_ENABLE, 500, NULL);
			}
		} else {
			hakios_say("bt-wcn: LE scan enable not taken\n");
		}
	} else {
		hakios_say("bt-wcn: LE scan parameters not taken\n");
	}
	if (stopping) {
		return;
	}
	(void)command(BTW_OP_WRITE_INQ_MODE, mode2, 1, 500, NULL);
	n = btw_inquiry(cmd, sizeof(cmd), (uint8_t)(inquiry * 100 / 128 + 1));
	if (n && transmit(cmd, n)) {
		bool done;

		/* (Command Status 0x0f for the inquiry, then results until Inquiry Complete) */
		(void)await(BTW_OP_INQUIRY, 500, NULL);
		done = listen(inquiry + 2);
		if (!done) {
			(void)command(BTW_OP_INQUIRY_CANCEL, NULL, 0, 500, NULL);
		}
	}
	hakios_say("bt-wcn: scan done: %u reports from %u addresses\n", scan_events, seen_count);
	for (unsigned i = 0; i < seen_count && i < 8; i++) {
		char text[24];

		btw_address_text(text, sizeof(text), seen[i].address);
		hakios_say("bt-wcn:   %s x%u best rssi %d\n", text, seen[i].count, seen[i].best);
	}
}

/*
 * sysctl kern.hakios.bt_state, read by libhakios-bluetool.dylib (darwin/userland/inject_bluetool.c, in BlueTool), which answers
 * bluetoothd's "boot" and "init" by it: 0 no controller of ours (bt_wcn unset or below 4), 1 its bring-up under way,
 * 2 Darwin's (board_bt_start succeeded), -1 the bring-up failed and the chip is powered down.
 */
static int bt_state;
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, bt_state, CTLFLAG_RD | CTLFLAG_LOCKED, &bt_state, 0,
    "the Bluetooth controller: 0 none, 1 coming up, 2 Darwin's, -1 failed");

/* ---- level 4: the controller handed to Darwin (board/bt_host.c carries bluetoothd's packets) ------------------------------------- */

/*
 * What board/bt_host.c's thread calls once the thread of this file has handed the powered controller over: whole H4 packets
 * through the UART this file set up. The two functions take one lock between them, so that whoever calls them (the bridge's one
 * thread, a test's two) does not interleave two packets' bytes on the wire or read the FIFO's word twice; the way back to the
 * loader (stopping) refuses both without taking it: its other cores are stopped, and a lock held by one of them never comes back.
 * Every wait is bounded: a packet's first byte by what the caller asks, the rest of it by 200 ms a byte and 500 ms + 200 us a
 * byte in all.
 */
static LCK_GRP_DECLARE(btw_lck_grp, "bt-wcn");
static LCK_MTX_DECLARE(btw_lock, &btw_lck_grp);
static bool handed, tx_lost;                    /* the controller is Darwin's; a packet went out in part: nothing more is sent */
static unsigned stray_said, resyncs, sent_packets, received_packets;
static uint8_t handed_address[6];
#define BRIDGE_IDLE_POLL_US 1000                /* (a byte at 115200 baud takes 87 us; the FIFO's 64 bytes and CTS/RTS cover a millisecond) */
#define BRIDGE_TX_WAIT_MS 250

/* What is left of a packet thrown away, to be in step again: bytes until the line has been quiet for 5 ms, 50 ms at the most. -1. */
static int
bridge_resync(void)
{
	uint64_t until = now_us() + 50000;
	unsigned dropped = rx_left;
	uint8_t byte;

	rx_left = 0;
	while (dropped < 65536 && now_us() < until && receive_byte(&byte, now_us() + 5000 < until ? now_us() + 5000 : until)) {
		dropped++;
	}
	resyncs++;
	hakios_say("bt-wcn: %u more bytes thrown away to be in step with the controller again\n", dropped);
	return -1;
}

/* BYTES h4[from..to) from the controller by END (each within 200 ms of the one before): true when all came */
static bool
bridge_fill(uint8_t *h4, unsigned from, unsigned to, uint64_t end)
{
	for (unsigned i = from; i < to; i++) {
		uint64_t t = now_us(), by = t + RX_BYTE_WAIT_US < end ? t + RX_BYTE_WAIT_US : end;

		if (t >= end || !receive_byte(&h4[i], by)) {
			return false;
		}
	}
	return true;
}

/* The controller's SoC debug log packet (its header taken, LENGTH bytes to come): read to its end and thrown away, counted. */
static void
bridge_skip_debug(const uint8_t *header, unsigned length)
{
	uint64_t end = now_us() + 500000ull + 200ull * length;
	unsigned got = 0;
	uint8_t byte;

	while (got < length) {
		uint64_t t = now_us();

		if (t >= end || !receive_byte(&byte, t + RX_BYTE_WAIT_US < end ? t + RX_BYTE_WAIT_US : end)) {
			break;
		}
		got++;
	}
	if (debug_packets++ == 0) {
		hakios_say("bt-wcn: SoC debug log packet (handle %#x, %u bytes) skipped, not handed on to Darwin\n", header[0] | header[1] << 8, length);
	}
	debug_bytes += 5 + got;
	if (got < length) {
		hakios_say("bt-wcn: SoC debug log packet cut short: %u of %u bytes\n", got, length);
	}
}

/* One whole packet to the controller: 0, or an errno. A packet that went out in part leaves the controller out of step with
 * what would follow: it is sent nothing more (a restart is what brings it back). */
static int
bridge_send(const uint8_t *h4, unsigned length)
{
	int error = 0;

	if (stopping || returning || !handed) {
		return ENXIO;
	}
	if (h4 == NULL || length < 4 || length > BT_H4_MOST || (h4[0] != BT_H4_COMMAND && h4[0] != BT_H4_ACL && h4[0] != BT_H4_SCO &&
	    h4[0] != BT_H4_ISO) || bt_h4_length(h4, length) != length) {
		return EINVAL;
	}
	lck_mtx_lock(&btw_lock);
	if (tx_lost) {
		error = EIO;
	} else if (!transmit(h4, length)) {
		tx_lost = true;
		hakios_say("bt-wcn: a packet of %u bytes went out in part, or not at all: the controller is out of step with what would "
		    "follow, and is sent nothing more\n", length);
		error = EIO;
	} else {
		sent_packets++;
	}
	lck_mtx_unlock(&btw_lock);
	return error;
}

/* One whole packet from the controller, its first byte waited for WAIT_MS at most (a debug log packet is not one: it is
 * read through and the wait goes on): its length; 0 when none came; -1 when the line was out of step (put back in step). */
static int
bridge_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline = now_us() + wait_ms * 1000ull, end;
	int result = 0;

	if (stopping || returning || !handed) {
		return -1;
	}
	if (h4 == NULL || room < 7) {
		return -1;
	}
	lck_mtx_lock(&btw_lock);
	for (;;) {
		unsigned header, length = 0;
		bool first;

		static bool idle_args;

		if (!idle_args) {
			idle_args = true;
			PE_parse_boot_argn("bt_idle", &bt_idle_on, sizeof(bt_idle_on));
			PE_parse_boot_argn("bt_idle_ms", &bt_idle_dark_ms, sizeof(bt_idle_dark_ms));
		}
		rx_poll_us = BRIDGE_IDLE_POLL_US;
		rx_grow_after = bt_idle_on != 0 ? now_us() + 20000 : 0;
		irq_wait = irq_on;
		first = receive_byte(&h4[0], deadline);
		irq_wait = false;
		rx_grow_after = 0;
		rx_poll_us = 100;
		if (!first) {
			/* (an RX error comes back at once, not at the deadline: waited out here, so that the caller's loop does not spin on it) */
			if (irq_on && bt_host_kicked) {
				break;                  /* (bluetoothd has a packet for carry to send) */
			}
			if (now_us() < deadline) {
				waitus(BRIDGE_IDLE_POLL_US);
				continue;
			}
			break;
		}
		header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
		if (header == 0) {
			/* (an in-band sleep byte the chip may still send, a lone 0x00: not the start of a packet) */
			if (stray_said++ < 8) {
				hakios_say("bt-wcn: a byte %#x from the controller where a packet was to begin: dropped\n", h4[0]);
			}
			if (now_us() < deadline) {
				continue;
			}
			break;
		}
		end = now_us() + 500000ull;
		if (!bridge_fill(h4, 1, header, end)) {
			hakios_say("bt-wcn: a packet from the controller cut short in its header\n");
			result = bridge_resync();
			break;
		}
		if (h4[0] == BT_H4_ACL) {
			unsigned debug_length;

			if (btw_debug_acl(h4 + 1, &debug_length)) {
				bridge_skip_debug(h4 + 1, debug_length);
				if (now_us() < deadline) {
					continue;
				}
				break;
			}
		}
		length = bt_h4_length(h4, header);
		if (length == 0 || length > room) {
			hakios_say("bt-wcn: a packet of %u bytes from the controller, room for %u: out of step\n", length, room);
			result = bridge_resync();
			break;
		}
		end += 200ull * length;
		if (!bridge_fill(h4, header, length, end)) {
			hakios_say("bt-wcn: a packet from the controller cut short in its %u bytes\n", length);
			result = bridge_resync();
			break;
		}
		received_packets++;
		result = (int)length;
		break;
	}
	lck_mtx_unlock(&btw_lock);
	return result;
}

/* bluetoothd's is not Broadcom's: a vendor command (OGF 0x3f) must never reach this chip (0xfc00 is its firmware loader, 0xfc48 its baud rate,
 * 0xfc14 its address ...); bt_host.c answers each in the kernel as long as BT_Q_VENDOR is on, and it is made to be, whatever bt_quirks= says */
static const struct board_bt_controller wcn_controller = {
	.name = "the WCN3990 on the UART", .send = bridge_send, .receive = bridge_receive, .address = handed_address,
	.required_quirks = BT_Q_VENDOR | BT_Q_VENDOR_EVENTS,
};

/* The controller's address now, read from it; then board_bt_start (IOKit's platform may not be up yet: EAGAIN, tried again for two
 * minutes). The controller stays powered: nothing is put back, the UART stays as it is. true when Darwin has it. */
static bool
handover(void)
{
	uint8_t chosen[6];
	int error = EAGAIN;

	(void)drain_rx();
	if (!read_address(handed_address) || !btw_address_usable(handed_address)) {
		hakios_say("bt-wcn: handed to Darwin: NOT: the controller's address could not be read, or is not usable\n");
		return false;
	}
	say_address("handed to Darwin: the controller's address", handed_address);
	if (address_source(chosen) && memcmp(chosen, handed_address, 6) != 0) {
		say_address("handed to Darwin: /chosen's mac-address-bluetooth0 is another (the service has the controller's)", chosen);
	}
	tx_wait_ms = BRIDGE_TX_WAIT_MS;
	tx_lost = false;
	rx_left = 0;
	handed = true;
	{
		uint32_t want = 1;

		PE_parse_boot_argn("bt_wcn_irq", &want, sizeof(want));
		PE_parse_boot_argn("bt_rx_poll", &bt_rx_poll, sizeof(bt_rx_poll));
		if (want != 0) {
			wr(SE(0x644), 0);
			wr(SE(0xe1c), BT_IRQ_ROUTE_S);
			if (gic_v3_spi_attach(BT_IRQ_SPI + 32, false, rx_irq_handler, NULL) == KERN_SUCCESS) {
				irq_on = true;
				bt_host_kick = rx_kick;
				bt_host_idle_ms = 100;
				hakios_say("bt-wcn: irq: the UART's SPI %u (intid %u) wakes the receive wait; backstop %llu ms%s\n", BT_IRQ_SPI,
				    BT_IRQ_SPI + 32, (unsigned long long)(RX_SAFETY_US / 1000), bt_rx_poll ? " (bt_rx_poll=1: the caller's 5 ms busy / 100 ms idle deadline instead)" : "");
			} else {
				hakios_say("bt-wcn: irq: SPI %u could not be attached: the receive wait stays a poll\n", BT_IRQ_SPI);
			}
		}
	}
	for (unsigned tries = 0; tries < 120 && error == EAGAIN && !stopping; tries++) {
		if (tries > 0) {
			waitms(1000);
		}
		error = board_bt_start(&wcn_controller);
	}
	if (error != 0) {
		handed = false;
		if (irq_on) {
			irq_on = false;
			bt_host_kick = NULL;
			bt_host_idle_ms = 5;
			gic_v3_spi_detach(BT_IRQ_SPI + 32);
		}
		hakios_say("bt-wcn: handed to Darwin: NOT: board_bt_start says %d\n", error);
		return false;
	}
	hakios_say("bt-wcn: handed to Darwin: the controller stays powered, packets whole through the UART at %u baud "
	    "(the service \"bluetooth\" has its address)\n", host_baud);
	return true;
}

/* ---- putting it all back ---------------------------------------------------------------------------------------------- */

/* Shared rollback: locks and sleeping are bypassed only at loader return. Idempotent. */
static void
bt_cleanup(void)
{
	if (uart_changed) {
		if (pulse_asked && !returning) {
			/* Linux's qca_power_off(): 2400 baud, the OFF byte, then the regulators (which stay on here, so this is all of it) */
			uart_stop_rx();
			if (source_hz != SOURCE_HZ && !dfs_on) {
				(void)set_source(btw_source_at(0));         /* the 7.3728 MHz the 2400 baud pulse was made for */
			}
			if (uart_init(pulse_sampling, false, BTW_BAUD_PULSE)) {
				(void)send_pulse("OFF (power down)", BTW_PULSE_OFF, BTW_BAUD_PULSE);
			}
		}
		wr(SE(0x604), 2);            /* abort M and S commands; bounded acknowledgement wait */
		wr(SE(0x634), 2);
		if (!wait_clear(SE(0x40), 0x1001, 1000)) {
			hakios_say("bt-wcn: UART abort timed out at cleanup\n");
		}
		wr(SE(0x614), 0);
		wr(SE(0x644), 0);
		wr(SE(0xe1c), 0);
		wr(SE(0x22c), 0);
		wr(SE(0x48), 0);
		wr(SE(0x4c), 0);
		uart_changed = false;
	}
	if (pins_changed) {
		for (unsigned i = 0; i < PIN_COUNT; i++) {
			wr(GPIO_CFG(pins[i]), saved_pins[i]);
		}
		pins_changed = false;
	}
	if (rails_voted || rf_added) {
		power_off();
	}
	if (rcg_changed) {
		for (unsigned i = 1; i < 5; i++) {
			wr(RCG(4 * i), saved_rcg[i]);
		}
		wr(RCG(0), saved_rcg[0] | 1);
		if (!wait_clear(RCG(0), 1, 500)) {
			hakios_say("bt-wcn: RCG restore timed out at cleanup\n");
		}
		rcg_changed = false;
	}
	if (added_votes) {
		hakios_say("bt-wcn: dropping GCC votes %#x\n", added_votes);
		wr(VOTE, rd(VOTE) & ~added_votes);
		added_votes = 0;
	}
}

/* From the way back to the loader (board/../loader_return.c wants one line to call it; see the report) */
void
hakios_bluetooth_quiesce(void)
{
	if (!se || !gcc) {
		return;
	}
	stopping = true;
	returning = true;
	bt_cleanup();
	returning = false;
}

static void
summary(void)
{
	static const struct { unsigned bit; const char *name; } names[] = {
		{ BTW_LOOK, "look" }, { BTW_CLOCKS, "clocks" }, { BTW_POWER, "power" }, { BTW_UART, "uart" },
		{ BTW_FIRMWARE, "firmware" }, { BTW_ADDRESS, "address" }, { BTW_HANDOVER, "handover" },
	};
	char line[96];
	unsigned at = 0;

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (reached & names[i].bit) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, " %s", names[i].name);
		}
	}
	hakios_say("bt-wcn: result: reached%s\n", reached ? line : " nothing");
	if (debug_packets) {
		hakios_say("bt-wcn: the controller's SoC debug log: %u ACL packets (handle 0x2edc), %u bytes, skipped\n", debug_packets, debug_bytes);
	}
	if (handed) {
		hakios_say("bt-wcn: the controller is Darwin's from here on (%u packets sent, %u received so far, %u resyncs)\n", sent_packets, received_packets,
		    resyncs);
		if (irq_on) {
			hakios_say("bt-wcn: irq: %u interrupts taken, %u waits, %u backstop timeouts, %u kicks\n", irq_hits, irq_waits, irq_timeouts, irq_kicks);
		}
	}
	if (stopped_at != NULL) {
		hakios_say("bt-wcn: stopped at: %s\n", stopped_at);
	} else {
		hakios_say("bt-wcn: all that was asked was done\n");
	}
}

#define STAGE(bit, text) do { reached |= (bit); hakios_say("bt-wcn: stage %s: ok\n", (text)); } while (0)
#define FAIL(text) do { stopped_at = (text); goto failed; } while (0)

static void
bt_thread(__unused void *arg, __unused wait_result_t result)
{
	const struct hakios_board *b = hakios_board();
	int level = 4, scan = 0, nvm = 0, pulse = 0, mpss = 0, baud_arg = 0;   /* bt_wcn default 4 (bluetoothd owns the chip) */
	unsigned steps, target = BTW_BAUD_INIT;
	bool looked = false;
	char patch_name[16] = "crbtfw21.tlv", nvm_name[16] = "crnv21.bin";

	PE_parse_boot_argn("bt_wcn", &level, sizeof(level));
	PE_parse_boot_argn("bt_wcn_scan", &scan, sizeof(scan));
	PE_parse_boot_argn("bt_wcn_nvm", &nvm, sizeof(nvm));
	if (!PE_parse_boot_argn("bt_wcn_baud", &baud_arg, sizeof(baud_arg)) && level == 4 && nvm == 0) {
		baud_arg = 3000000;     /* Linux's own for a wcn399x; 115200 is too slow for audio. bt_wcn_baud=0: stay there */
	}
	if (!PE_parse_boot_argn("bt_wcn_pulse", &pulse, sizeof(pulse))) {
		pulse = btw_pulse_default(level);
	}
	PE_parse_boot_argn("mpss", &mpss, sizeof(mpss));
	{
		int probe = 0;

		PE_parse_boot_argn("bt_wcn_probe", &probe, sizeof(probe));
		probe_asked = probe != 0;
	}
	debug_packets = debug_bytes = 0;
	handed = false;
	host_baud = BTW_BAUD_INIT;
	file_baud = 0;
	steps = btw_steps(level);
	shared_ours = mpss == 0;
	pulse_asked = pulse != 0;
	have_version = false;
	if (nvm != BTW_NVM_STOCK && nvm != BTW_NVM_KEEP_FLOW) {
		nvm = BTW_NVM_FIRST_RUN;
	}
	hakios_say("bt-wcn: level %d (steps %#x), scan %u s, NVM mode %d, power pulses %s, Wi-Fi %s\n", level, steps,
	    btw_scan_seconds(scan), nvm, pulse ? "on (Linux's wcn399x power-on; bt_wcn_pulse=0 turns them off)" : "off", mpss ? "may be running (its rails are left on)" : "off (the shared rails are ours)");
	if (baud_arg != 0) {
		hakios_say("bt-wcn: bt_wcn_baud=%d: the controller is taken to %s baud before the firmware (Linux's order: vendor command 0xfc48, then the host)\n", baud_arg,
		    baud_arg == 1 ? "the stock file's" : "that");
	}
	if (probe_asked) {
		hakios_say("bt-wcn: bt_wcn_probe=1: after the power pulse the TX baud is measured (loopback, TX pin parked) and HCI_Reset's answer is read off the RX line at 115200 and at other RX bauds\n");
	}
	se = ml_io_map(SE_BASE, 0x4000);
	wrapper = ml_io_map(WRAP_BASE, 0x1000);
	gcc = ml_io_map(b->clocks.gcc, GCC_SIZE);
	tlmm = ml_io_map(b->pins.tlmm, TLMM_SIZE);
	if (!se || !wrapper || !gcc || !tlmm) {
		hakios_say("bt-wcn: mapping failed\n");
		stopped_at = "mapping";
		goto done;
	}
	if (!look(&looked)) {
		FAIL("the engine is clocked already and is not a free UART");
	}
	STAGE(BTW_LOOK, "look");
	if (!(steps & BTW_CLOCKS)) {
		goto done;
	}
	if (!clocks_on()) {
		FAIL("the engine's clocks");
	}
	if (!engine_ready(&looked)) {
		FAIL("the engine is not a free UART");
	}
	STAGE(BTW_CLOCKS, "clocks");
	if (!(steps & BTW_POWER)) {
		goto done;
	}
	if (!power_on()) {
		FAIL("the regulators");
	}
	STAGE(BTW_POWER, "power");
	if (pulse_asked) {
		hakios_say("bt-wcn: power pulse sequence (Linux qca_regulator_init, unverified here): 2400 baud + 0x%02x, 115200 baud + 0x%02x, %u ms, "
		    "port opened again with flow control, then HCI_Reset\n", BTW_PULSE_OFF, BTW_PULSE_ON, BTW_PULSE_BOOT_MS);
	}
	{
		/* 32 first: the probe measured this engine at 32x (logs/011500-run.log: the 115200 setting at sampling 16 sent 56050 baud) */
		static const struct { unsigned sampling; bool flow; } ways[] = { { 32, true }, { 32, false }, { 16, true }, { 16, false } };
		bool answered = false;

		for (unsigned w = 0; w < sizeof(ways) / sizeof(ways[0]) && !answered && !stopping; w++) {
			if (pulse_asked) {
				/* the pulse sequence has its own flow control (off for the pulses, on after the re-init, CTS ignored as the second
				 * try): one way a sampling. No loopback here: the probe bytes would go out on the TX line the chip's power circuit
				 * decodes; it is run once at the end, if nothing answered. */
				if (!ways[w].flow) {
					continue;
				}
				if (!pulse_boot(ways[w].sampling)) {
					FAIL("the UART's FIFOs or divider");
				}
				if (probe_asked) {
					probe_stage(ways[w].sampling, true);
				}
				answered = first_words() != 0;
				continue;
			}
			if (w > 0) {
				uart_stop_rx();
			}
			if (!uart_init(ways[w].sampling, ways[w].flow, BTW_BAUD_INIT)) {
				FAIL("the UART's FIFOs");
			}
			uart_state("after setup");
			uart_loopback();
			if (probe_asked) {
				probe_stage(ways[w].sampling, ways[w].flow);
			}
			hakios_say("bt-wcn: sending HCI_Reset\n");
			answered = transmit(reset, sizeof(reset)) && await(BTW_OP_RESET, 500, NULL) == 0;
			uart_state(answered ? "answered" : "no answer");
		}
		if (!answered && pulse_asked) {
			hakios_say("bt-wcn: nothing answered after the pulse sequence at either sampling; the engine's own loopback, once\n");
			uart_loopback();
			FAIL("no answer to HCI_Reset (the power pulse sequence at both samplings tried)");
		}
		if (!answered) {
			FAIL("no answer to HCI_Reset (all four UART ways tried)");
		}
	}
	if (!have_version) {
		hakios_say("bt-wcn: sending Qualcomm EDL_PATCH_GETVER\n");
		if (!transmit(getver, sizeof(getver)) || !wait_version(&version)) {
			FAIL("no version answer");
		}
	}
	/* (by the ROM version, as btqca's qca_uart_setup takes the low 16 bits of soc_id << 16 | rom_ver: 0x201 -> crbtfw21.tlv; the SoC
	 * id itself, 0x40010214 on a WCN3990, would give 24) */
	btw_firmware_names(version.rom, patch_name, nvm_name, sizeof(patch_name));
	hakios_say("bt-wcn: firmware files by this ROM version: /fw/%s and /fw/%s\n", patch_name, nvm_name);
	STAGE(BTW_UART, "uart");
	if (!(steps & BTW_FIRMWARE) && btw_scan_seconds(scan) > 0) {
		scan_stage(btw_scan_seconds(scan));
	}
	if (!(steps & BTW_FIRMWARE)) {
		goto done;
	}
	/* the baud the controller is taken to before the firmware: bt_wcn_baud=N (1: the stock file's own, with bt_wcn_nvm=1); any other N as given; 0 or no change: 115200 */
	if (baud_arg == 1 && nvm == BTW_NVM_STOCK) {
		target = nvm_file_baud(nvm_name);
		if (target == 0) {
			target = BTW_BAUD_INIT;
		}
	} else if (baud_arg > 1) {
		target = (unsigned)baud_arg;
	}
	if (target != BTW_BAUD_INIT) {
		int moved = baud_up(target);

		if (moved < 0) {
			FAIL("the controller answers at neither 115200 baud nor the baud asked for");
		}
		if (moved == 0) {
			target = BTW_BAUD_INIT;
		}
	}
	if (!download_patch(patch_name)) {
		FAIL("the patch was not taken");
	}
	if (!download_nvm(nvm_name, nvm, target)) {
		FAIL("the configuration was not taken");
	}
	hakios_say("bt-wcn: sending HCI_Reset after the firmware\n");
	/* (10 s: Linux's HCI_INIT_TIMEOUT for qca_send_reset; the chip may still be applying the patch and the configuration) */
	if (!reset_after_firmware()) {
		FAIL("no answer to HCI_Reset after the firmware");
	}
	{
		/* (Linux's older rome flow asks the version again after the configuration: the patch's own version says whether the patch took) */
		struct btw_version after;

		if (transmit(getver, sizeof(getver)) && wait_version(&after)) {
			hakios_say("bt-wcn: after the firmware: patch version %#x (the controller said %#x before, the patch file has %#x): %s\n", after.patch, version.patch,
			    file_patch_version, after.patch == file_patch_version ? "the patch is in" : "NOT the patch file's version");
		} else {
			hakios_say("bt-wcn: the version was not answered after the firmware (not needed for the rest)\n");
		}
	}
	STAGE(BTW_FIRMWARE, "firmware");
	(void)disable_soc_logging();
	(void)command(BTW_OP_READ_LOCAL_VER, NULL, 0, 500, NULL);
	address_stage();
	STAGE(BTW_ADDRESS, "address");
	if (btw_scan_seconds(scan) > 0) {
		scan_stage(btw_scan_seconds(scan));
	}
	if (steps & BTW_HANDOVER) {
		if (stopping || !handover()) {
			FAIL("the controller was not handed to Darwin");
		}
		STAGE(BTW_HANDOVER, "handover");
		bt_state = 2;
		hakios_say("bt-wcn: kern.hakios.bt_state 2 (Darwin's)\n");
	}
	goto done;
 failed:
	hakios_say("bt-wcn: bring-up stopped; powering down\n");
 done:
	if (!handed && bt_state == 1) {
		bt_state = -1;
	}
	if (!handed) {
		bt_cleanup();
	}
	summary();
	hakios_say("bt-wcn: done\n");
	thread_terminate(current_thread());
}

void
hakios_bluetooth_init(void)
{
	int level = 4;   /* default 4 on the Mi 9T (2026-12-17): Bluetooth is on; bt_wcn=0 turns it off */
	thread_t thread;

	/*
	 * Boot-arg bt_wcn=LEVEL (default 4 on the Mi 9T, 2026-12-17): off when 0; -1 reads and logs the clock controller's registers of the UART's clock (and its DFS
	 * table), the UART's pins and the engine if its clocks happen to be on; 1 also votes the engine's clocks and reads the engine, with
	 * nothing powered; 2 also powers the chip, sets the UART up and asks the chip's ROM for HCI_Reset and its version; 3 also sends its
	 * firmware (the configuration changed in RAM for 115200 baud) and writes its address. At levels up to 3 all is powered down and put
	 * back before the run ends; 4 does what 3 does and then hands the controller, left powered, to Darwin's bluetoothd (board/bt_host.c:
	 * the service "bluetooth" with the address the chip has, the kernel control com.apple.uart.sk.bluetooth, a Skywalk channel). The Mi 9T's WCN3990 only.
	 * bt_wcn_irq=0 (default 1): after the handover the idle wait for the controller's first byte sleeps on the UART engine's interrupt (SPI 604)
	 * in place of the 1 ms to 50 ms polling sleeps, with a 1 s backstop (bt_rx_poll=1: the old 5 ms busy / 100 ms idle end); "bt-wcn: irq:" lines every 5 s say how many interrupts came.
	 * bt_wcn_scan=SECONDS at level 2, 3 or 4, after the chip's ROM or firmware answered: listen that long (30 at most) to LE advertisements
	 * and then to a classic inquiry, and log the addresses and signal strengths heard (default 0: no scan).
	 * bt_wcn_nvm=N how the chip's configuration file is treated at level 3: 0 (default) changes baud rate, in-band sleep and software
	 * flow control in a RAM copy for 115200 baud; 1 sends the file as it is (the chip may move to 3.2 Mbaud and go silent); 2 changes
	 * the baud rate and the sleep but keeps the software flow control bit.
	 * bt_wcn_baud=N the controller's baud at level 3, Linux's wcn399x order: after its version is known, before the firmware, the vendor command 0xfc48 with N's
	 * code at 115200, then the host's UART to N (the engine's clock moved to the entry of btw_source_at that makes N: 230400 the 7.3728 MHz it has, 460800 14.7456,
	 * 921600 29.4912, 1 and 2 Mbaud 64 MHz, 3 Mbaud 96, 3.2 Mbaud 102.4, 3.5 Mbaud 112, 4 Mbaud 128), HCI_Reset at N to check it (not answered: back to 115200 and
	 * asked there); the configuration then asks for N as well (modes 0 and 2). N = 1 with bt_wcn_nvm=1 means the stock file's own baud (3200000 for the phone's).
	 * Default 0: 115200 all through. After the configuration an HCI_Reset that is not answered is tried again at the file's baud, 115200 and 230400, the answer
	 * (or the bytes that came) logged.
	 * bt_wcn_pulse=N Linux's wcn399x power-on (hci_qca.c qca_regulator_init, every time it powers the chip): 2400 baud and the byte 0xc0, 115200
	 * baud and 0xfc, 100 ms to boot, the port opened again with RTS/CTS flow control, then the first commands; 2400 baud and 0xc0 again
	 * before power-down. Default 1 from level 2 on; 0 sends no pulse and tries the four UART ways (sampling 32 or 16, flow control on or
	 * off) with HCI_Reset straight away. The phone's engine measured 32 clocks a bit (logs/011500-run.log), so sampling 32 is tried first
	 * (dividers 96 and 2); sampling 16 (192 and 4) is the fallback for an engine that samples 16 times.
	 * bt_wcn_probe=1 a diagnostic at level 2 or 3, off by default: after the power pulse, before the first command, the engine's real TX baud is measured (64
	 * bytes through its own loopback, TX pin parked, at the 115200 and the 2400 setting), HCI_Reset is sent and every byte the chip sends back is logged
	 * with its time for 300 ms while the RX pin's level is read as fast as the bus allows (edges, the first 5 ms at 20 us a step, the narrowest pulse and the
	 * baud it implies), then the same with only the receiver's clock changed to 230400, 460800, 921600, 1000000, 2000000 and 3000000 baud (those the
	 * 7.3728 MHz source reaches within 2 percent; the others are logged as not reachable).
	 * mpss=N is Wi-Fi's (board/sm7150_mpss.c) and only read here: when it is on, the rails the chip's Wi-Fi side shares are left on at the end.
	 */
	PE_parse_boot_argn("bt_wcn", &level, sizeof(level));
	if (btw_steps(level) == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990) || strcmp(hakios_board()->name, "davinci") != 0) {
		hakios_say("bt-wcn: this is not the Mi 9T (davinci) with a WCN3990: nothing done\n");
		return;
	}
	if (!hakios_board()->clocks.gcc || !hakios_board()->pins.tlmm) {
		hakios_say("bt-wcn: the board lists no clock controller or pins\n");
		return;
	}
	if (btw_steps(level) & BTW_HANDOVER) {
		bt_state = 1;   /* (before the thread runs: BlueTool may ask first, and waits for it) */
	}
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else if (bt_state == 1) {
		bt_state = -1;
	}
}
