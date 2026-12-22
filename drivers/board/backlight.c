/*
 * The panel's light, for any device: one driver; what differs between devices is the board's data
 * (board/board.h, from arch/arm64/boot/dts/NAME/board.dts), and the arithmetic is board/backlight_core.h
 * (tested on the host: workbench/backlight_test.c, and the driver itself: workbench/backlight_driver_test.c).
 *
 * What Darwin sees: the sysctls hw.backlight.* (any user may write the first four; the injected library
 * components/brightness/inject_brightness.c is who does, for the slider of Control Center and Settings and
 * for the switch of automatic brightness):
 *
 *   level      0 to 1000: the slider (Darwin's DisplayBrightness times 1000). Written while the brightness
 *              is automatic, it moves the automatic curve by the difference, as on an iPhone
 *   auto       0 or 1: automatic brightness (Darwin's DisplayBrightnessAuto)
 *   power      the display: 1 on, 0 off (the panel dark), 2 dimmed (at most level 150); written by
 *              components/brightness/inject_backlight.c from Darwin's display modes (the side button, the idle timer)
 *   lux        the ambient light in thousandths of a lux. Written: a reading of the "virtual" sensor
 *              (QEMU, tests, or user space with a sensor of its own); read: the light in use
 *   cap        the most it may show while the phone is hot (bsd/dev/board/thermal.c), 1000 otherwise
 *   shown      what is on the panel now, 0 to 1000 (it moves towards the level, see bl_step())
 *   raw        the last number the panel was given (backend dcs)
 *   offset     the user's move of the automatic curve
 *   backend    "dcs", "soft" or "none"; als: where the light readings come from
 *
 * A driver of a real light sensor reports with hakios_als_report(millilux, name).
 *
 * The backends:
 *
 *   dcs    MIPI DCS set_display_brightness (0x51) to a DSI panel, through a Qualcomm DSI controller
 *          (2.2 or later: SM7325, SM7350, SM8x50 ...) in its command FIFO -- the controller's "test
 *          pattern" store, which Linux's display driver uses where it may not use memory. The
 *          controller is the one the firmware set the panel going with; nothing of its setup is
 *          changed, only a command added. Every read and write is behind the same checks of clocks as
 *          the display scan (bsd/dev/board/adreno.c): the display block's power switch and the bus
 *          clock of its registers. A command that could not be sent is tried again a moment later;
 *          three in a row the controller does not report sent within 20 ms stop this backend for the
 *          run (but for one last try at the run's end, to leave the panel lit for the loader).
 *   soft   no panel to tell: the display driver (MiniIOMobileFramebuffer.cpp) darkens every pixel on
 *          its way to the panel, from a copy in memory, so a new level is shown at once even when no
 *          new frame comes. Works anywhere (QEMU); costs a copy of each frame.
 *   none   nothing (the default where nothing is known and backlight=0).
 *
 * Boot-args (each overrides the profile of the board, so another device can be tried without a new
 * kernel):
 *
 *   backlight=0        off (default): nothing touched, no sysctls answer anything but "none"
 *   backlight=1        the profile's backend, read only: the DSI controller's version and state logged
 *   backlight=2        the profile's backend in use
 *   bl_backend=dcs|soft|none
 *   bl_dsi=ADDRESS     the DSI controller's registers (physical)
 *   bl_min= bl_max=    the panel's numbers for the lowest and the highest brightness
 *   bl_bytes=1|2       how many bytes the panel's 0x51 takes; bl_le=1: least significant first
 *   bl_level=N         the level at boot (default 600)
 *   bl_auto=0 or 1     automatic brightness from the start (default 1; Darwin's Auto-Brightness switch then follows it; 0: by hand)
 *   bl_floor=N         backend soft: what is kept of a pixel at level 0, of 256 (default 24)
 *   als_smooth=0 or 1  (default 1) calm automatic brightness: the light sensor's readings are filtered (a spike-proof average)
 *                      and the panel follows a change of the light only after it held for a while; 0: every reading acted on at once
 *   als_tau_up_ms=N    als_smooth: the filter's time constant when the light rises (default 1500)
 *   als_tau_down_ms=N  als_smooth: ... when it falls (default 3000)
 *   als_hyst=N         als_smooth: how far the filtered light must be from the last one acted on, in 256ths of a stop
 *                      (log2; default 80, about a quarter: 25 %), besides the dwell below
 *   als_hold_up_ms=N   als_smooth: how long a brighter light must hold beyond that (default 1500)
 *   als_hold_down_ms=N als_smooth: how long a dimmer light must hold (default 4000)
 *   als_log_ms=N       als_smooth: while the light changes, a line "backlight: als raw .. filtered .. reported .." at most this often (default 3000; 0 none)
 *   backlight_tick=1   the old clock of this thread: it looks at the light every 200 ms while settled and every 50 ms otherwise.
 *                      default 0: it sleeps until a reading or a change pokes it (the light sensor reports on change, as Android's
 *                      sensor events do) with a 1 s safety wake; a 50 ms timer runs only during a ramp or a retried send, and a held als_smooth step wakes it when its hold is due
 *
 * Screen off (hw.backlight.power 0), each piece with its own boot-arg (and pm_screen_cpu / _ddr / _gpu, pm_e_dark, pm_dark_look_ms in
 * cpufreq.c, th_dark_period_ms in thermal.c):
 *
 *   pm_screen=0           (default 1) none of the clock caps below (cpufreq.c: the processors, the small cluster; ddr.c; the GPU)
 *   fb_dark=0             (default 1) the display engine's autorefresh is stopped while dark and restored lit (cmdpanel.c): a
 *                         command-mode panel is otherwise sent a frame at every tear pulse, 60 times a second, from DDR
 *   panel_sleep=1         (default 0) DCS display-off (0x28) then sleep-in (0x10, 120 ms) when dark; sleep-out (0x11), 120 ms,
 *                         display-on (0x29) when lit again. The order the panel's own device tree gives (dsi-panel-ss-fhd-ea-f10-cmd.dtsi:
 *                         qcom,mdss-dsi-off-command "28 00", "10 00" delay 0x78); not on by default because the wake has not been seen
 *                         on this phone (the panel's init registers are assumed to survive sleep-in, as on every Samsung DDIC we know)
 *   dark_wakers=0         (default 1) buttons, touch, thermal and the plug watch look less often while dark
 *   screen_off_test=T:D   side button pressed T s after boot (the way iOS gets it), D s later pressed again: see below
 *
 * Adding a device: backlight { } in its arch/arm64/boot/dts/NAME/board.dts -- the panel's
 * qcom,mdss-dsi-bl-min-level / -max-level, qcom,mdss-dsi-bl-inverted-dbv (MSB first), the panel's mode --
 * and in its SoC's file the DSI controller (mdss_dsi0 "dsi_ctrl") and the display clock controller's
 * offsets (Linux dispcc-*.c). `tools/boards.py new --dts` reads most of it from the device tree. Until
 * then the boot-args above do the same, and a board not described at all gets backend soft.
 */
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/input.h>      /* hakios_touch_post(): the side button of screen_off_test */

#include "kernel.h"
#include "backlight_core.h"
#include "board.h"
#include "log.h"

#define say hakios_say

/* ---- what differs between devices ----------------------------------------------------------------- */

enum bl_backend { BL_NONE, BL_DCS, BL_SOFT };
static const char *const bl_backend_names[] = { "none", "dcs", "soft" };

/*
 * What is used: the board's values (board/board.h: arch/arm64/boot/dts/NAME/board.dts backlight { }, and its SoC's
 * clocks { } and display { }) with the boot-args over them.
 */
struct bl_profile {
	const char *board;              /* /chosen darwin-board */
	enum bl_backend backend;
	/* backend dcs */
	uint32_t dsi;                   /* the DSI controller's registers (dt: mdss_dsi0 "dsi_ctrl") */
	uint32_t raw_min, raw_max;      /* the panel's numbers: qcom,mdss-dsi-bl-min-level, -max-level (without HBM) */
	uint32_t raw_restore;           /* what the panel is left at for the loader (qcom,mdss-brightness-init-level) */
	uint8_t bytes;                  /* 0x51 takes 1 or 2 bytes */
	bool little_endian;             /* (2 bytes) least significant first: no qcom,mdss-dsi-bl-inverted-dbv */
	bool video_mode;                /* a video-mode panel: commands go between frames */
	/* the clocks the DSI controller's registers need (the same chain as the display scan) */
	uint32_t gcc, gcc_disp_ahb_cbcr;
	uint32_t dispcc, dispcc_core_gdscr, dispcc_ahb_cbcr;
};

/* the profile in use: the board's, with the boot-args over it */
static struct bl_profile profile;
static uint32_t mode;                   /* backlight=: 0 off, 1 look only, 2 in use */
static bool chosen;
/* (the display driver asks, from its own thread, while the drivers are started: the second to ask waits for the first's answer) */
static LCK_GRP_DECLARE(bl_lock_group, "backlight");
static LCK_MTX_DECLARE(bl_choose_lock, &bl_lock_group);

static void
bl_choose(void)
{
	const struct hakios_board *board = hakios_board();
	char backend[8];
	uint32_t value;

	lck_mtx_lock(&bl_choose_lock);
	if (chosen) {
		lck_mtx_unlock(&bl_choose_lock);
		return;
	}
	bzero(&profile, sizeof(profile));
	if (board == NULL) {
		profile.backend = BL_SOFT;      /* a board the table has not got: only what is safe anywhere */
		profile.board = "unknown";
	} else {
		profile.board = board->name;
		profile.backend = board->backlight.type == HAKIOS_BACKLIGHT_DCS ? BL_DCS :
		    board->backlight.type == HAKIOS_BACKLIGHT_SOFT ? BL_SOFT : BL_NONE;
		profile.dsi = board->backlight.dsi;
		profile.raw_min = board->backlight.raw_min;
		profile.raw_max = board->backlight.raw_max;
		profile.raw_restore = board->backlight.raw_restore;
		profile.bytes = board->backlight.bytes;
		profile.little_endian = board->backlight.lsb_first != 0;
		profile.video_mode = board->backlight.video_mode != 0;
		profile.gcc = board->clocks.gcc;
		profile.gcc_disp_ahb_cbcr = board->clocks.gcc_disp_ahb_cbcr;
		profile.dispcc = board->clocks.dispcc;
		profile.dispcc_core_gdscr = board->clocks.dispcc_mdss_gdscr;
		profile.dispcc_ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr;
	}
	if (!PE_parse_boot_argn("backlight", &mode, sizeof(mode))) {
		mode = 0;
	}
	mode = mode > 2 ? 2 : mode;
	if (PE_parse_boot_argn("bl_backend", backend, sizeof(backend))) {
		profile.backend = strcmp(backend, "dcs") == 0 ? BL_DCS : strcmp(backend, "soft") == 0 ? BL_SOFT : BL_NONE;
	}
	if (PE_parse_boot_argn("bl_dsi", &value, sizeof(value))) {
		profile.dsi = value;
	}
	if (PE_parse_boot_argn("bl_min", &value, sizeof(value))) {
		profile.raw_min = value;
	}
	if (PE_parse_boot_argn("bl_max", &value, sizeof(value))) {
		profile.raw_max = value;
	}
	if (PE_parse_boot_argn("bl_bytes", &value, sizeof(value))) {
		profile.bytes = (uint8_t)value;
	}
	if (PE_parse_boot_argn("bl_le", &value, sizeof(value))) {
		profile.little_endian = value != 0;
	}
	if (mode == 0) {
		profile.backend = BL_NONE;
	}
	/*
	 * A lowest number of 0 would make the slider's lowest a black panel (Darwin's lowest brightness is dim,
	 * not dark: dark is the display off); one byte holds no more than 255.
	 */
	if (profile.backend == BL_DCS && (profile.dsi == 0 || profile.dispcc == 0 || profile.gcc == 0 ||
	    profile.raw_min == 0 || profile.raw_max <= profile.raw_min || (profile.bytes != 1 && profile.bytes != 2) ||
	    (profile.bytes == 1 && profile.raw_max > 0xff))) {
		say("backlight: %s: no complete DCS profile (DSI %#x, %u to %u, %u bytes): nothing done\n", profile.board,
		    profile.dsi, profile.raw_min, profile.raw_max, profile.bytes);
		profile.backend = BL_NONE;
	}
	chosen = true;                  /* (last: whoever finds it set finds the profile filled) */
	lck_mtx_unlock(&bl_choose_lock);
}

/* ---- state ------------------------------------------------------------------------------------- */

static volatile uint32_t user_level = 600;      /* the slider */
static volatile uint32_t automatic = 1;             /* automatic brightness */
static volatile uint32_t power = 1;             /* the display: 0 off, 1 on, 2 dimmed (hw.backlight.power) */
static volatile uint32_t thermal_cap = BL_LEVEL_MAX;    /* the most the panel may show while the phone is hot */
static volatile int32_t auto_offset;            /* the user's move of the curve */
static volatile uint32_t ambient_mlx = 300000;  /* the light around, thousandths of a lux (an office until told) */
static const char *ambient_source = "virtual";
static volatile uint32_t ambient_filt_mlx = 300000;     /* als_smooth: the filtered light, what the thread follows */
static TUNABLE(uint32_t, als_smooth, "als_smooth", 1);
static TUNABLE(uint32_t, als_tau_up_ms, "als_tau_up_ms", 1500);
static TUNABLE(uint32_t, als_tau_down_ms, "als_tau_down_ms", 3000);
static TUNABLE(uint32_t, als_hyst, "als_hyst", 80);
static TUNABLE(uint32_t, als_hold_up_ms, "als_hold_up_ms", 1500);
static TUNABLE(uint32_t, als_hold_down_ms, "als_hold_down_ms", 4000);
static TUNABLE(uint32_t, als_log_ms, "als_log_ms", 3000);
static TUNABLE(uint32_t, backlight_tick, "backlight_tick", 0);  /* 1: the old 50 ms / 200 ms clock (see the header) */
static uint64_t als_last_ns;                            /* the last reading's time */
static volatile bool als_fresh;
static bool als_have;                                   /* a reading was filtered already */
static uint32_t als_reported_mlx = 300000;                       /* what the thread last acted on (for the log) */
static uint32_t als_raw_mlx;
static volatile uint32_t shown_level;           /* on the panel now, 0 to 1000 */
static volatile uint32_t shown_raw;
static volatile uint32_t soft_dim = 256;        /* backend soft: what the display driver keeps of a pixel */
static uint32_t soft_floor = 24;
static bool broken;                             /* backend dcs: something went wrong, nothing more is written */
static uint32_t unsent;                         /* backend dcs: commands not sent in time, one after another */
static bool error_said;                         /* backend dcs: the controller's error said, for the commands since */
static int poke;                                /* the thread's wait channel */
static volatile uint32_t power_changes;         /* how many times hw.backlight.power went to or from 0 (the power meter's windows, chg_hold.c) */
static bool panel_sleep_wanted;                 /* boot-arg panel_sleep (default 0) */
static bool panel_asleep;                       /* sleep-in was sent and sleep-out has not been */
static uint32_t fb_dark_wanted = 1;             /* boot-arg fb_dark (default 1) */
static uint32_t dark_wakers_wanted = 1;         /* boot-arg dark_wakers (default 1) */
static bool fb_paused;                          /* the autorefresh was stopped by this file (cmdpanel.c has the saved values) */
static void (*soft_redraw)(void);

static volatile uint32_t pokes;                 /* how many times it was poked: what a turn of the thread read may be older */

static void
bl_poke(void)
{
	pokes++;
	thread_wakeup(&poke);
}

/* ---- backend dcs: a Qualcomm DSI controller (dsi_ctrl_reg.h, dsi_ctrl_hw_cmn.c of Linux's SDE driver) --- */

#define DSI_HW_VERSION                  0x000
#define DSI_CTRL                        0x004
#define   DSI_CTRL_ENABLE               (1u << 0)
#define   DSI_CTRL_VIDEO_MODE           (1u << 1)
#define   DSI_CTRL_CMD_MODE             (1u << 2)
#define DSI_STATUS                      0x008
#define   DSI_STATUS_CMD_MDP_BUSY       (1u << 2)
#define DSI_COMMAND_MODE_DMA_CTRL       0x03c
#define   DMA_CTRL_EMBEDDED             (1u << 28)
#define   DMA_CTRL_LOW_POWER            (1u << 26)
#define   DMA_CTRL_BROADCAST            (3u << 30)
#define DSI_DMA_CMD_LENGTH              0x04c
#define DSI_CMD_MODE_DMA_SW_TRIGGER     0x090
#define DSI_INT_CTRL                    0x110
#define   INT_CMD_DMA_DONE              (1u << 0)
#define   INT_VIDEO_DONE                (1u << 16)
#define   INT_ERROR                     (1u << 24)
/* the status bits of INT_CTRL (written 1: cleared); the others enable interrupts and are kept as they are */
#define   INT_STATUS_BITS               (0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | \
	                                 0x1000000u | 0x10000000u | 0x40000000u)
#define DSI_TEST_PATTERN_GEN_CTRL       0x15c
#define   TPG_CMD_DMA_FIFO              ((1u << 1) | (1u << 2) | (3u << 16))   /* TPG on, its DMA FIFO, our pattern */
#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL 0x17c
#define DSI_TPG_DMA_FIFO_RESET          0x1ec
#define DSI_SIZE                        0x400

#define CBCR_ENABLE                     (1u << 0)
#define CBCR_OFF                        (1u << 31)
#define GDSC_POWER_ON                   (1u << 31)

static vm_offset_t dsi, gcc, dispcc;

/* (each write has reached the controller before the next line runs: a command follows its payload) */
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "time.h"

/*
 * May the DSI controller's registers be touched now? The display block powered, the bus clock of its
 * registers running. With MAY_ENABLE (level 2, and every command) a clock the firmware left off is
 * turned on, as the display scan does (the same two writes, and only those), and GCC's put back as it
 * was found when the display block turns out to be powered down after all. Without it (level 1, which
 * only looks) nothing is written: a clock that is off is an answer, and no register behind it is read.
 * Every command looks again: whoever else might take the clock away.
 */
static bool
dsi_reachable(bool may_enable)
{
	uint32_t clock, found;

	if (gcc == 0 || dispcc == 0 || dsi == 0) {
		return false;
	}
	found = rd(gcc + profile.gcc_disp_ahb_cbcr);
	if (!(found & CBCR_ENABLE)) {
		if (!may_enable) {
			return false;
		}
		wr(gcc + profile.gcc_disp_ahb_cbcr, found | CBCR_ENABLE);
		delay(10000);
		if (!(rd(gcc + profile.gcc_disp_ahb_cbcr) & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
			return false;
		}
	}
	/* (read through the clock just made sure of: the display clock controller's registers need it) */
	if (!(rd(dispcc + profile.dispcc_core_gdscr) & GDSC_POWER_ON)) {
		if (!(found & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
		}
		return false;
	}
	clock = rd(dispcc + profile.dispcc_ahb_cbcr);
	if (clock & CBCR_OFF) {
		if (!may_enable) {
			return false;
		}
		wr(dispcc + profile.dispcc_ahb_cbcr, clock | CBCR_ENABLE);
		delay(10000);
		if (rd(dispcc + profile.dispcc_ahb_cbcr) & CBCR_OFF) {
			return false;
		}
	}
	return true;
}

static bool
dcs_start(void)
{
	uint32_t version, control;

	gcc = ml_io_map(profile.gcc, 0x80000);
	dispcc = ml_io_map(profile.dispcc, 0x4000);
	dsi = ml_io_map(profile.dsi, DSI_SIZE);
	if (!dsi_reachable(mode >= 2)) {
		say("backlight: dcs: the display block is off or its registers have no clock%s: nothing done\n",
		    mode >= 2 ? "" : " (backlight=1 turns none on)");
		return false;
	}
	version = rd(dsi + DSI_HW_VERSION);
	control = rd(dsi + DSI_CTRL);
	say("backlight: dcs: DSI controller at %#x: version %u.%u (%#x), ctrl %#x (%s%s%s), status %#x, dma ctrl %#x, int %#x\n",
	    profile.dsi, version >> 28, version >> 16 & 0xfff, version, control, control & DSI_CTRL_ENABLE ? "on" : "OFF",
	    control & DSI_CTRL_VIDEO_MODE ? ", video" : "", control & DSI_CTRL_CMD_MODE ? ", command" : "", rd(dsi + DSI_STATUS),
	    rd(dsi + DSI_COMMAND_MODE_DMA_CTRL), rd(dsi + DSI_INT_CTRL));
	if (version >> 28 != 2 || (version >> 16 & 0xfff) < 2) {
		say("backlight: dcs: not a DSI controller of 2.2 or later (no command FIFO): nothing done\n");
		return false;
	}
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller is off (the firmware did not leave the panel lit through it): nothing done\n");
		return false;
	}
	if (((control & DSI_CTRL_VIDEO_MODE) != 0) != profile.video_mode) {
		say("backlight: dcs: the controller runs a %s-mode panel, the profile says %s mode: going by the controller\n",
		    control & DSI_CTRL_VIDEO_MODE ? "video" : "command", profile.video_mode ? "video" : "command");
		profile.video_mode = (control & DSI_CTRL_VIDEO_MODE) != 0;
	}
	return true;
}

/* commands not sent in time, one after another, that stop the backend for the run */
#define DCS_UNSENT_MAX                  3

/* wait until `bit` of INT_CTRL is set, at most `us` microseconds */
static bool
int_wait(uint32_t bit, uint64_t us)
{
	uint64_t until = now_us() + us;

	while (!(rd(dsi + DSI_INT_CTRL) & bit)) {
		if (now_us() > until) {
			return false;
		}
		delay(20);
	}
	return true;
}

static void
int_clear(uint32_t bits)
{
	wr(dsi + DSI_INT_CTRL, (rd(dsi + DSI_INT_CTRL) & ~INT_STATUS_BITS) | bits);
}

/*
 * The DMA control and command mode as the firmware left them, taken once: a send cut off half way (the other cores stopped
 * at the run's end while this one was in dcs_send()) leaves them changed, and the next send -- the run's end's own -- is not
 * to take that for what was found and put it back so.
 */
static bool found_known, found_cmd_mode;
/* boot-arg bl_log=1: each brightness sent said, the first 40 (whether the slider reaches the panel at all) */
static TUNABLE(uint32_t, bl_log, "bl_log", 0);
static uint32_t bl_logged;
static uint32_t found_dma_control;

static bool dcs_send_words(const uint32_t *words, unsigned n, uint32_t length, uint32_t raw);

static bool
dcs_send(uint32_t raw)
{
	uint32_t words[4], length = 0;
	unsigned n = bl_dcs_brightness_words(raw, profile.bytes, profile.little_endian, 0, words, &length);

	return dcs_send_words(words, n, length, raw);
}

/*
 * A DCS short write with one parameter (data type 0x15) through the same command path as the brightness: for
 * panel_autorefresh=2 (cmdpanel.c), set_tear_on (0x35 0x00), which this phone's UEFI does not send and without which the panel gives no
 * tear-effect pulses. False if the backend is not DCS or the controller is not reachable.
 */
static bool
hakios_backlight_dcs_short(uint8_t command, uint8_t parameter)
{
	uint32_t words[2] = { (uint32_t)command | (uint32_t)parameter << 8 | (uint32_t)DSI_DT_DCS_SHORT_WRITE_1 << 16 |
		                  (uint32_t)DSI_CMD_LAST << 24, 0 };

	if (profile.backend != BL_DCS || dsi == 0 || broken) {
		return false;
	}
	return dcs_send_words(words, 2, 4, 0x10000u | command);
}

static bool
dcs_send_words(const uint32_t *words, unsigned n, uint32_t length, uint32_t raw)
{
	uint32_t control, dma_control;
	bool sent, error;
	uint64_t began = now_us();

	/* (`broken' is the caller's to look at: the run's end tries once more even so) */
	if (n == 0 || !dsi_reachable(true)) {
		return false;
	}
	control = rd(dsi + DSI_CTRL);
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller has been switched off: no more commands this run\n");
		broken = true;
		return false;
	}
	if (profile.video_mode) {
		/* between two frames: the end of one, then the command in the blanking after it */
		int_clear(INT_VIDEO_DONE);
		(void)int_wait(INT_VIDEO_DONE, 40000);
	} else {
		/* not while a frame is on its way to a command-mode panel (about half of every frame) */
		uint64_t until = now_us() + 20000;

		while ((rd(dsi + DSI_STATUS) & DSI_STATUS_CMD_MDP_BUSY) && now_us() < until) {
			delay(50);
		}
	}
	if (!found_known) {
		found_dma_control = rd(dsi + DSI_COMMAND_MODE_DMA_CTRL);
		found_cmd_mode = (control & DSI_CTRL_CMD_MODE) != 0;
		found_known = true;
	}
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, control | DSI_CTRL_CMD_MODE);       /* (Linux's driver does the same for a video panel) */
	}
	/*
	 * The error bit too: it stays set until it is cleared, and one the firmware left (or a command of
	 * long ago) would otherwise be taken for this command's.
	 */
	int_clear(INT_CMD_DMA_DONE | INT_ERROR);
	/* (an empty FIFO to begin with: a send cut off half way may have left words of its own in it) */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	/* the command into the FIFO, then the length, embedded mode, high speed, this controller alone, and go */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, TPG_CMD_DMA_FIFO);
	for (unsigned i = 0; i < n; i++) {
		wr(dsi + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, words[i]);
	}
	dma_control = found_dma_control;
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, (dma_control & ~(DMA_CTRL_BROADCAST | DMA_CTRL_LOW_POWER)) | DMA_CTRL_EMBEDDED);
	wr(dsi + DSI_DMA_CMD_LENGTH, length);
	wr(dsi + DSI_CMD_MODE_DMA_SW_TRIGGER, 1);
	sent = int_wait(INT_CMD_DMA_DONE, 20000);
	/* the FIFO emptied and the pattern generator off, as after every command of Linux's */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, dma_control);
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, rd(dsi + DSI_CTRL) & ~DSI_CTRL_CMD_MODE);
	}
	int_clear(INT_CMD_DMA_DONE);
	if (!sent) {
		/* (one may be lost to a moment's trouble; more in a row and the controller is not listening) */
		broken = broken || ++unsent >= DCS_UNSENT_MAX;
		say("backlight: dcs: brightness %u NOT SENT in 20 ms (int %#x, status %#x)%s\n", raw, rd(dsi + DSI_INT_CTRL),
		    rd(dsi + DSI_STATUS), broken ? ": no more commands this run" : "");
		return false;
	}
	unsent = 0;
	if (bl_log && bl_logged < 40) {
		bl_logged++;
		say("backlight: dcs: brightness %u sent (%llu us, words %#x %#x, status was %#x)\n", raw,
		    (unsigned long long)(now_us() - began), words[0], words[1], rd(dsi + DSI_STATUS));
	}
	/* said once, not again for every command after it while the controller keeps saying it */
	error = (rd(dsi + DSI_INT_CTRL) & INT_ERROR) != 0;
	if (error && !error_said) {
		say("backlight: dcs: the controller reports an error after brightness %u (int %#x)\n", raw, rd(dsi + DSI_INT_CTRL));
	}
	error_said = error;
	(void)began;
	return true;
}

/* ---- the light, followed ------------------------------------------------------------------------- */

/* the light at `level': false when the panel could not be told (then it is to be tried again) */
static bool
apply(uint32_t level)
{
	shown_level = level;
	switch (profile.backend) {
	case BL_DCS: {
		uint32_t raw = bl_level_to_raw(level, profile.raw_min, profile.raw_max);

		if (raw == shown_raw) {
			break;
		}
		if (broken || !dcs_send(raw)) {
			return false;
		}
		shown_raw = raw;
		break;
	}
	case BL_SOFT: {
		uint32_t dim = bl_level_to_dim(level, soft_floor);

		if (dim != soft_dim) {
			soft_dim = dim;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
	}
	default:
		break;
	}
	return true;
}

/*
 * The screen-off power state's panel part, run by the backlight thread (never by the sysctl: a panel command waits). Dark: the display
 * engine's autorefresh stopped (fb_dark), then, with panel_sleep=1, display-off and sleep-in; lit: sleep-out, 120 ms, display-on,
 * then the autorefresh back, then the light (the thread's own apply). Every step said once.
 */
extern bool hakios_cmdpanel_dark_quiesced(bool dark);   /* the same without its lock, for the loader's way back */
extern bool hakios_cmdpanel_dark(bool dark);            /* cmdpanel.c: true when the autorefresh was stopped / restored */

static bool
dcs_command0(uint8_t command)
{
	uint32_t words[2] = { (uint32_t)command | (uint32_t)DSI_DT_DCS_SHORT_WRITE_0 << 16 | (uint32_t)DSI_CMD_LAST << 24, 0 };

	if (profile.backend != BL_DCS || dsi == 0) {
		return false;
	}
	return dcs_send_words(words, 2, 4, 0x20000u | command);
}

static void
panel_wait_ms(uint32_t ms, bool may_block)
{
	if (may_block) {
		delay_for_interval(ms, NSEC_PER_MSEC);
	} else {
		delay(ms * 1000);       /* (the run's end: interrupts off, nothing may sleep) */
	}
}

static bool fb_gated;
extern void hakios_display_dark(bool dark, bool kick);

static void
screen_dark_enter(void)
{
	if (profile.backend != BL_DCS || broken) {
		return;
	}
	if ((fb_dark_wanted != 0 && !profile.video_mode) || panel_sleep_wanted) {
		/* the display driver stops flipping and waiting first: a sleeping panel takes nothing over (adreno.c hakios_display_dark) */
		hakios_display_dark(true, false);
		fb_gated = true;
	}
	if (fb_dark_wanted != 0 && !profile.video_mode) {
		fb_paused = hakios_cmdpanel_dark(true);
	}
	if (panel_sleep_wanted) {
		bool off = dcs_command0(0x28), sleep = off && dcs_command0(0x10);

		panel_asleep = off;     /* (display-off sent: wake sends the whole way back, a sleep-out to a panel that is awake does nothing) */
		if (sleep) {
			panel_wait_ms(120, true);
		}
		say("backlight: dark: panel display-off %s, sleep-in %s%s\n", off ? "sent" : "NOT SENT", sleep ? "sent" : "NOT SENT",
		    fb_paused ? "; autorefresh stopped" : "");
	} else if (fb_paused) {
		say("backlight: dark: display engine autorefresh stopped (fb_dark)\n");
	}
}

static void
screen_dark_leave(bool may_block)
{
	if (panel_asleep) {
		bool out = dcs_command0(0x11), on;

		panel_wait_ms(120, may_block);
		on = dcs_command0(0x29);
		panel_asleep = !(out && on);
		say("backlight: lit: panel sleep-out %s, display-on %s\n", out ? "sent" : "NOT SENT", on ? "sent" : "NOT SENT");
	}
	if (fb_paused) {
		fb_paused = !(may_block ? hakios_cmdpanel_dark(false) : hakios_cmdpanel_dark_quiesced(false));
		say("backlight: lit: display engine autorefresh %s\n", fb_paused ? "NOT RESTORED" : "restored");
	}
	if (fb_gated) {
		fb_gated = false;
		hakios_display_dark(false, may_block);  /* (the latest surface is flushed; not on the way back to the loader) */
	}
}

/*
 * The display off: the panel dark (a DSI panel at brightness 0: black, and back at once; the software light:
 * every pixel black). Not the panel's display-off command, which would need its power-on sequence again.
 * False, as apply()'s, when the panel could not be told.
 */
static bool
apply_dark(void)
{
	shown_level = 0;
	switch (profile.backend) {
	case BL_DCS:
		if (shown_raw == 0) {
			break;
		}
		if (broken || !dcs_send(0)) {
			return false;
		}
		shown_raw = 0;
		break;
	case BL_SOFT:
		if (soft_dim != 0) {
			soft_dim = 0;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
	default:
		break;
	}
	return true;
}

/* dimmed (the idle timer's first step, or Darwin's dimmed display mode): at most this */
#define BL_DIMMED_MAX   150

#define TICK_MS         50
/*
 * The longest the thread sleeps with nothing to do: a recheck only, since the readings and the changes poke it. Android's
 * way is the same: the light sensor's event wakes the brightness controller, and nothing polls while the light is steady.
 */
#define BL_SAFETY_MS    1000

/* the light the thread works from: the filtered one (als_smooth) or the last reading as it came */
static uint32_t
als_in(void)
{
	return als_smooth ? ambient_filt_mlx : ambient_mlx;
}

/* als_smooth: is the filtered light further than als_hyst (256ths of a stop) from the one last acted on? */
static bool
als_off_reference(uint32_t millilux, uint32_t reference_millilux)
{
	uint32_t a = bl_log2_lux_q8(millilux), b = bl_log2_lux_q8(reference_millilux);

	return (a > b ? a - b : b - a) > als_hyst;
}

/*
 * How long the thread sleeps when nothing pokes it (the wait's timeout). Settled and automatic: the light is only looked at
 * when a reading comes (bl_poke), so the timer is the safety recheck. A ramp, or a send that failed and is tried again, is
 * animated at the pace of bl_step() (TICK_MS). A step of the light waiting for its hold (als_smooth) wakes when the hold is
 * due: a reading may not come again to say so. backlight_tick=1 gives the old 200 ms / 50 ms clock.
 */
static uint32_t
bl_wait_ms(bool settled, uint64_t moved_since, int moved_dir)
{
	uint64_t ns, due;
	uint32_t ms;

	if (backlight_tick) {
		return settled ? 4 * TICK_MS : TICK_MS;
	}
	if (!settled) {
		return TICK_MS;
	}
	if (moved_since == 0) {
		return BL_SAFETY_MS;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	due = moved_since + (uint64_t)(moved_dir > 0 ? als_hold_up_ms : als_hold_down_ms) * 1000000ull;
	ms = ns >= due ? 0 : (uint32_t)((due - ns) / 1000000ull) + 1;
	return ms < 5 ? 5 : ms;         /* (5 ms: the leeway's own size; no busier than that) */
}

static void
bl_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t now = user_level << 10;        /* in 1024ths of a level */
	uint32_t reference_mlx = als_in(), target = automatic ? bl_auto_target(reference_mlx, auto_offset) : user_level;
	int32_t seen_offset = auto_offset;
	uint64_t moved_since = 0;       /* als_smooth: when the filtered light first stood off the reference (0: it does not) */
	int moved_dir = 0;
	bool dark = false, entered = false;
	bool behind = !apply(user_level);       /* the panel not told what `now' is: to be tried again */

	/* the fade and the light sensor are not frames: the E cluster (amp_kthr_e), and 5 ms of leeway on the 50 ms ticks */
	hakios_thread_prefer_e(HK_E_KPOLL, "backlight");
	for (;;) {
		/*
		 * What the sysctls and the other drivers set, each read once a turn: one that changes in the
		 * middle of a turn is not seen as two different things in it (the change pokes the thread,
		 * and the next turn sees it).
		 */
		uint32_t seen = pokes, on = power, cap = thermal_cap, lux = als_in(), goal, want;
		bool by_hand = automatic == 0;

		want = by_hand ? user_level : bl_auto_target(lux, auto_offset);
		if (on == 0) {
			/* dark once the panel was told; until then tried again every tick (no use once broken) */
			if (!dark) {
				dark = apply_dark();
				if (dark && !entered) {
					entered = true;
					screen_dark_enter();
				}
			}
			behind = true;                  /* lit again at once, where it was, when it is switched on */
			if (dark || broken) {
				assert_wait(&poke, THREAD_UNINT);
			} else {
				assert_wait_timeout_with_leeway(&poke, THREAD_UNINT, TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY, TICK_MS, hakios_kthr_leeway_ms(5), NSEC_PER_MSEC);
			}
			if (pokes != seen) {
				clear_wait(current_thread(), THREAD_AWAKENED);  /* (as at the loop's end: poked since `power' was read) */
				continue;
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		dark = false;
		if (entered) {
			entered = false;
			screen_dark_leave(true);
			behind = true;
		}

		if (by_hand) {
			target = want;
		} else if (auto_offset != seen_offset || als_fresh) {
			/* the user's own move of the curve: at once */
			seen_offset = auto_offset;
			als_fresh = false;
			als_reported_mlx = lux;
			reference_mlx = lux;
			target = want;
			moved_since = 0;
		} else if (!als_smooth) {
			if (bl_lux_moved(lux, reference_mlx)) {
				reference_mlx = lux;
				target = want;
			}
		} else if (!als_off_reference(lux, reference_mlx)) {
			moved_since = 0;        /* back within the band: a flicker, forgotten */
		} else {
			int dir = lux > reference_mlx ? 1 : -1;
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
			if (moved_since == 0 || dir != moved_dir) {
				moved_since = ns ? ns : 1;
				moved_dir = dir;
			} else if (ns - moved_since >= (uint64_t)(dir > 0 ? als_hold_up_ms : als_hold_down_ms) * 1000000ull) {
				/* a step that held: followed (the panel ramps there, bl_step()) */
				reference_mlx = lux;
				target = want;
				moved_since = 0;
				als_reported_mlx = lux;
				if (als_log_ms) {
					printf("backlight: als step: raw %u.%03u filtered %u.%03u reported %u.%03u lux -> level %u\n", als_raw_mlx / 1000,
					    als_raw_mlx % 1000, lux / 1000, lux % 1000, lux / 1000, lux % 1000, want);
				}
			}
		}
		goal = on == 2 && target > BL_DIMMED_MAX ? BL_DIMMED_MAX : target;
		goal = goal > cap ? cap : goal;
		if (now != goal << 10) {
			/* by hand: there in a fifth of a second; automatic: bl_step()'s pace */
			now = by_hand ? (now < goal << 10 ? now + ((goal << 10) - now + 3) / 4 :
			    now - (now - (goal << 10) + 3) / 4) : bl_step(now, goal << 10);
			behind = true;
		}
		if (behind) {
			behind = !apply((now + 512) >> 10);
		}
		/* asleep until poked only with nothing more to do: a send that failed is tried again at the next tick */
		if (now == goal << 10 && by_hand && (!behind || broken)) {
			assert_wait(&poke, THREAD_UNINT);
		} else {
			/* (automatic and settled: the light's readings poke the thread; see bl_wait_ms) */
			assert_wait_timeout_with_leeway(&poke, THREAD_UNINT, TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY,
			    bl_wait_ms(now == goal << 10 && !behind, moved_since, moved_dir), hakios_kthr_leeway_ms(5), NSEC_PER_MSEC);
		}
		/*
		 * A poke that came after this turn read what it acted on and before the wait above was
		 * declared has woken nobody: without this look the thread would sleep on what it no longer
		 * knows to be true -- for good, where it waits without a time.
		 */
		if (pokes != seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- for other parts of the kernel -------------------------------------------------------------- */

/* the display driver: is the light made in software (then it keeps a copy of the frame to darken) */
bool
hakios_backlight_soft(void)
{
	bl_choose();
	return profile.backend == BL_SOFT;
}

/* ... how much of a pixel to keep (256: all), and whom to tell when that changes */
uint32_t
hakios_backlight_dim(void)
{
	return soft_dim;
}

void
hakios_backlight_set_redraw(void (*redraw)(void))
{
	soft_redraw = redraw;
}

/* the thermal limiter (bsd/dev/board/thermal.c): the most the panel may show, 0 to 1000 */
void
hakios_backlight_set_cap(uint32_t level)
{
	level = level > BL_LEVEL_MAX ? BL_LEVEL_MAX : level;
	if (level != thermal_cap) {
		thermal_cap = level;
		bl_poke();
	}
}

/* a light sensor's reading */
void
hakios_als_report(uint32_t millilux, const char *source)
{
	bool new_source = ambient_source != source;

	ambient_mlx = millilux;
	ambient_source = source;
	als_raw_mlx = millilux;
	if (als_smooth) {
		/*
		 * A moving average in 1/1000 lux, a time constant per direction (the eye minds a dark screen more than a bright
		 * one), and a reading cannot move it by more than a factor of 2.5 either way: the ALS sees the panel's own light and
		 * a hand, a spike of the sensor is not the room. The first reading is taken as it is.
		 */
		uint64_t ns, dt, hi, lo;
		uint32_t f = ambient_filt_mlx, in = millilux, tau;
		static uint64_t log_ns;

		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		if (!als_have || new_source) {
			f = in;
			als_fresh = true;       /* the first light is acted on at once */
		} else {
			dt = (ns - als_last_ns) / 1000000ull;
			dt = dt > 60000 ? 60000 : dt;
			hi = (uint64_t)f * 5 / 2 + 1000;
			lo = (uint64_t)f * 2 / 5;
			in = in > hi ? (uint32_t)hi : in < lo ? (uint32_t)lo : in;
			tau = in > f ? als_tau_up_ms : als_tau_down_ms;
			f = (uint32_t)(((uint64_t)f * tau + (uint64_t)in * dt) / (tau + dt ? tau + dt : 1));
		}
		als_have = true;
		als_last_ns = ns;
		if (als_log_ms && f != ambient_filt_mlx && ns - log_ns >= (uint64_t)als_log_ms * 1000000ull &&
		    als_off_reference(f, als_reported_mlx)) {
			log_ns = ns;
			printf("backlight: als raw %u.%03u filtered %u.%03u reported %u.%03u lux\n", millilux / 1000, millilux % 1000,
			    f / 1000, f % 1000, als_reported_mlx / 1000, als_reported_mlx % 1000);
		}
		ambient_filt_mlx = f;
	} else {
		ambient_filt_mlx = millilux;
	}
	if (automatic) {
		bl_poke();
	}
}

/* ---- sysctl hw.backlight ------------------------------------------------------------------------ */

extern void hakios_pm_screen(bool off);
extern void hakios_led_screen(bool screen_off);

/* the screen-off power state, the parts that are not the panel's: the clock caps (cpufreq.c, ddr.c, adreno) and the wakers */
extern void hakios_buttons_dark(bool dark);     /* buttons.c: polled every 32 ms, not 16 */
extern void hakios_gt9889_dark(bool dark);      /* gt9889.c: 32 ms or 500 ms (interrupt) between looks, a finger down still fast */
extern void hakios_thermal_dark(bool dark);     /* thermal.c: a look every 5 s, not 1 s */
extern void hakios_adsp_dark(bool dark);        /* adsp.c: the USB port looked at every 2 s, not 500 ms */
extern void hakios_sleep_stats_dark(bool dark); /* sleep_stats.c: the SoC's sleep counters said at the change and every 5 s while dark */

volatile uint32_t hakios_screen_dark;          /* 1 while dark with dark_wakers=1: the link threads (adsp.c, mpss.c, wifi.c) back off further */

static void
hakios_dark_wakers(bool dark)
{
	hakios_screen_dark = dark ? 1 : 0;
	hakios_buttons_dark(dark);
	hakios_gt9889_dark(dark);
	hakios_thermal_dark(dark);
	hakios_adsp_dark(dark);
	hakios_sleep_stats_dark(dark);
}

static void
screen_power_changed(bool off)
{
	hakios_pm_screen(off);                  /* (pm_screen=0 turns the clock caps off: cpufreq.c) */
	hakios_led_screen(off);                 /* (the notification light shows only on a dark display) */
	if (dark_wakers_wanted != 0) {
		hakios_dark_wakers(off);
	}
}

/*
 * Every change of the display's power goes through here, one at a time: the change of `power` and the caps it brings (the processors', the
 * memory's, the GPU's, the wakers') are one step, so that a dark and a lit that overlap (the sysctl of Darwin and the test's own) cannot
 * leave a lit screen with the memory and the GPU at their lowest.
 */
static LCK_MTX_DECLARE(power_lock, &bl_lock_group);

static void
set_power(uint32_t value)
{
	lck_mtx_lock(&power_lock);
	{
		const uint32_t was = power;

		power = value;
		if ((was == 0) != (value == 0)) {
			power_changes++;
			screen_power_changed(value == 0);
		}
	}
	lck_mtx_unlock(&power_lock);
}

/* for the power meter (chg_hold.c): the display's state, and how many times it went to or from dark */
uint32_t hakios_backlight_power(uint32_t *changes);
uint32_t
hakios_backlight_power(uint32_t *changes)
{
	if (changes != NULL) {
		*changes = power_changes;
	}
	return power;
}

SYSCTL_NODE(_hw, OID_AUTO, backlight, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the panel's light");

static int
sysctl_level SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	uint32_t value = *(volatile uint32_t *)arg1;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (arg1 == &user_level) {
		value = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
		user_level = value;
		if (automatic) {
			/* by hand while automatic: the curve moves by the difference */
			auto_offset = (int32_t)value - (int32_t)bl_auto_level(als_in());
		}
	} else if (arg1 == &automatic) {
		value = value != 0;
		if (value != automatic) {
			auto_offset = 0;
		}
		automatic = value;
	} else if (arg1 == &power) {
		set_power(value > 2 ? 1 : value);
	} else if (arg1 == &ambient_mlx) {
		ambient_mlx = value;
		ambient_filt_mlx = value;       /* (set by hand: taken as it is, not filtered, and acted on at once) */
		als_have = false;
		als_fresh = true;
		ambient_source = "virtual";
	}
	bl_poke();
	return 0;
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &user_level), 0, sysctl_level, "IU", "the slider, 0 to 1000");
SYSCTL_PROC(_hw_backlight, OID_AUTO, auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &automatic), 0, sysctl_level, "IU", "automatic brightness");
SYSCTL_PROC(_hw_backlight, OID_AUTO, power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &power), 0, sysctl_level, "IU", "the display: 0 off, 1 on, 2 dimmed");
SYSCTL_PROC(_hw_backlight, OID_AUTO, lux, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &ambient_mlx), 0, sysctl_level, "IU", "ambient light, thousandths of a lux");
SYSCTL_UINT(_hw_backlight, OID_AUTO, shown, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_level), 0,
    "on the panel now, 0 to 1000");
SYSCTL_UINT(_hw_backlight, OID_AUTO, raw, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_raw), 0,
    "the panel's number");
SYSCTL_UINT(_hw_backlight, OID_AUTO, cap, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &thermal_cap), 0,
    "the most the panel may show while the phone is hot");
SYSCTL_INT(_hw_backlight, OID_AUTO, offset, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &auto_offset), 0,
    "the user's move of the automatic curve");

static int
sysctl_names SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const char *name = arg2 == 0 ? bl_backend_names[profile.backend] : ambient_source;

	return SYSCTL_OUT(req, name, strlen(name) + 1);
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, backend, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_names, "A",
    "dcs, soft or none");
SYSCTL_PROC(_hw_backlight, OID_AUTO, als, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 1, sysctl_names, "A",
    "where the light readings come from");

/*
 * boot-arg screen_off_test=T:D (default none): an automatic screen-off test, no person needed. T seconds after boot the side button is
 * pressed (a button event posted as the buttons' driver posts one, so Darwin goes through its real display-off: SpringBoard locks, the
 * display mode goes Off and inject_backlight.c writes hw.backlight.power 0); when the display is dark it stays so D seconds; then the side
 * button is pressed again and the display lights. If Darwin has not answered 15 s after a press (not yet up, a call or alarm holding the
 * screen) the kernel turns hw.backlight.power itself and says so: the clock caps and wakers then act, but iOS keeps drawing (the line
 * says "forced"), so such a window is not a locked phone's. The power meter (chg_hold.c) separates the windows by screen state.
 */
static uint32_t test_at_s, test_hold_s;

static void
test_press(const char *what)
{
	hakios_touch_post(HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 0, 0);
	delay_for_interval(150, NSEC_PER_MSEC);
	hakios_touch_post(HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0);
	say("screen_off_test: side button pressed (%s), display power now %u\n", what, power);
}

static uint64_t
uptime_s(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_SEC;
}

/* wait up to `limit` s for the display to be dark (`dark`) or lit; the seconds it took, or -1 */
static int
test_wait(bool dark, unsigned limit)
{
	for (unsigned ms = 0; ms < limit * 1000; ms += 100) {
		if ((power == 0) == dark) {
			return (int)(ms / 1000);
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	return (power == 0) == dark ? (int)limit : -1;
}

/*
 * The press, and if Darwin has not answered in 8 s (the window server busy, the press lost) one more; then 7 s more before the caller
 * forces. (A first press that was only very slow would be undone by the second: the log shows both presses.)
 */
static int
test_press_wait(const char *what, bool dark)
{
	int took;

	test_press(what);
	took = test_wait(dark, 8);
	if (took < 0) {
		say("screen_off_test: no answer to the press in 8 s: pressed once more\n");
		test_press(what);
		took = test_wait(dark, 7);
	}
	return took;
}

static void
test_force(uint32_t value)
{
	set_power(value);
	bl_poke();
}

static void
screen_off_test_thread(__unused void *argument, __unused wait_result_t result)
{
	int took;
	uint64_t dark_at;

	while (uptime_s() < test_at_s) {
		delay_for_interval(500, NSEC_PER_MSEC);
	}
	say("screen_off_test: %llu s after boot: display off for %u s, then on\n", (unsigned long long)uptime_s(), test_hold_s);
	took = test_press_wait("off", true);
	if (took < 0) {
		say("screen_off_test: Darwin did not turn the display off in 15 s: FORCED hw.backlight.power=0 (iOS keeps drawing)\n");
		test_force(0);
	} else {
		say("screen_off_test: display dark after %d s (Darwin's own display-off)\n", took);
	}
	dark_at = uptime_s();
	while (uptime_s() < dark_at + test_hold_s) {
		delay_for_interval(250, NSEC_PER_MSEC);
	}
	took = test_press_wait("on", false);
	if (took < 0) {
		say("screen_off_test: Darwin did not light the display in 15 s: FORCED hw.backlight.power=1\n");
		test_force(1);
	} else {
		say("screen_off_test: display lit after %d s\n", took);
	}
	say("screen_off_test: done: the display was dark from %llu s to about %llu s after boot\n", (unsigned long long)dark_at,
	    (unsigned long long)(uptime_s() - (uint64_t)MAX(took, 0)));
}

/* ---- start and end ------------------------------------------------------------------------------- */

void
hakios_backlight_init(void)
{
	thread_t thread;
	uint32_t value;

	bl_choose();
	if (PE_parse_boot_argn("bl_level", &value, sizeof(value))) {
		user_level = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
	}
	if (PE_parse_boot_argn("bl_auto", &value, sizeof(value))) {
		automatic = value != 0;
	}
	if (PE_parse_boot_argn("bl_floor", &value, sizeof(value))) {
		soft_floor = value > 256 ? 256 : value;
	}
	/*
	 * Off by default again (davinci 2026-12-13: dark 1.52 -> 1.34 W, but a lock and a press of the power key by hand
	 * woke the panel at full brightness, then flashing until a brightness was set by hand)
	 */
	panel_sleep_wanted = false;
	if (PE_parse_boot_argn("panel_sleep", &value, sizeof(value))) {
		panel_sleep_wanted = value != 0;
	}
	PE_parse_boot_argn("fb_dark", &fb_dark_wanted, sizeof(fb_dark_wanted));
	PE_parse_boot_argn("dark_wakers", &dark_wakers_wanted, sizeof(dark_wakers_wanted));
	{
		char spec[24];

		if (PE_parse_boot_arg_str("screen_off_test", spec, sizeof(spec))) {
			char *colon = NULL;
			unsigned long at = strtoul(spec, &colon, 10), hold = colon != NULL && *colon == ':' ? strtoul(colon + 1, NULL, 10) : 0;
			thread_t test;

			test_at_s = (uint32_t)at;
			test_hold_s = (uint32_t)hold;
			if (hold >= 5 && hold <= 3600 && at <= 86400 && kernel_thread_start(screen_off_test_thread, NULL, &test) == KERN_SUCCESS) {
				thread_deallocate(test);
			} else {
				say("backlight: screen_off_test=%s: want T:D, D from 5 to 3600 seconds: no test\n", spec);
			}
		}
	}
	say("backlight: board %s, backend %s%s, level %u%s\n", profile.board, bl_backend_names[profile.backend],
	    mode == 1 ? " (backlight=1: looking only)" : "", user_level, automatic ? ", automatic" : "");
	if (profile.backend == BL_DCS) {
		if (!dcs_start() || mode < 2) {
			profile.backend = BL_NONE;
			return;
		}
		say("backlight: dcs: the panel's brightness is ours: %u to %u, %u byte%s%s, %s mode\n", profile.raw_min,
		    profile.raw_max, profile.bytes, profile.bytes == 1 ? "" : "s", profile.bytes == 2 ?
		    (profile.little_endian ? " LSB first" : " MSB first") : "", profile.video_mode ? "video" : "command");
		{
			/*
			 * panel_autorefresh=2 (cmdpanel.c, which runs too early for this path): the panel's tear-effect
			 * pulses on, set_tear_on (DCS 0x35, mode 0), which this phone's UEFI never sends.
			 */
			int autorefresh = 0;

			if (PE_parse_boot_argn("panel_autorefresh", &autorefresh, sizeof(autorefresh)) && autorefresh == 2 &&
			    !profile.video_mode) {
				say("backlight: dcs: set_tear_on (0x35 0x00) to the panel, for panel_autorefresh=2: %s\n",
				    hakios_backlight_dcs_short(0x35, 0x00) ? "sent" : "NOT SENT");
			}
		}
	}
	if (profile.backend == BL_NONE) {
		return;
	}
	if (kernel_thread_start(bl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "backlight");
		thread_deallocate(thread);
	}
}

/*
 * At the run's end (and on a panic's way out): the panel left lit for the loader and whatever comes next (also when it was dark).
 * Tried also when the backend stopped for the run: a dark panel is worse than one more command the controller may not
 * send, and a send has its own limits of time.
 */
void
hakios_backlight_quiesce(void)
{
	if (profile.backend == BL_DCS) {
		screen_dark_leave(false);       /* (a panel put to sleep, or its autorefresh stopped, is woken first: the loader needs the frames) */
	}
	if (profile.backend != BL_DCS || profile.raw_restore == 0) {
		return;
	}
	if (dcs_send(profile.raw_restore)) {
		say("backlight: at the run's end: the panel back at %u\n", profile.raw_restore);
	}
}
