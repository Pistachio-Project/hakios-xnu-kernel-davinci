/*
 * A command-mode panel's frames. A DSI command-mode panel (the Pixel 4a's) takes a frame only when it is sent one,
 * where a video-mode panel is scanned out all the time: the framebuffer Darwin draws into is the memory the display
 * engine reads, so without this the screen stays on the last frame the boot loader sent. This turns on the
 * autorefresh of each pingpong block that does tear checks: the engine then sends the frame at every tear-effect
 * pulse of the panel.
 *
 *   panel_autorefresh=1    autorefresh on, at every pulse, for each pingpong whose tear check is on
 *   panel_autorefresh=-1   a look: each pingpong's tear check and autorefresh read and said, nothing written
 *   panel_autorefresh=2    for a loader that left NO tear check on (the Mi 9T's Mu UEFI): pingpong 0's tear check is
 *                          programmed as Linux's dpu_hw_pp_setup_tearcheck() does, the TE pin muxed to mdp_vsync, then
 *                          as 1. Boot-args for the panel's numbers (defaults: the Mi 9T's ss_fhd_ea_f10, phone.dts):
 *                          panel_vdisplay=2340 panel_vtotal=2488 panel_fps=60 panel_te_pin=10 (0: leave the pin alone)
 *                          panel_vsync_hz=19200000 (disp_cc_mdss_vsync_clk)
 *
 * Where the blocks are is the SoC file's display { pingpong } (PINGPONG_0; the others 0x800 apart). Registers, from
 * Linux's DPU driver (dpu_hw_pingpong.c): PP_TEAR_CHECK_EN +0x000 (bit 0), PP_AUTOREFRESH_CONFIG +0x030 (bit 31 on,
 * the low 16 bits the pulses between frames).
 *
 * The display engine has to be on and clocked when this runs, or touching it can stop the phone: the boot loader
 * leaves it so on a phone that shows its own text. No check here can tell in advance; hence the boot argument.
 * Nothing is undone on the way back: the loader draws on the same panel afterwards and needs the frames too.
 *
 * From the Pixel 4a's Darwin 16.5 port (devices/sunfish/drivers/gpu/hakios.cmdpanel.c), where it ran on the phone.
 */
#include <kern/startup.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define PP_BLOCKS               4u
#define PP_STRIDE               0x800u
#define PP_TEAR_CHECK_EN        0x000u
#define PP_SYNC_CONFIG_VSYNC    0x004u  /* dpu_hw_pingpong.c: bit 19 counter on, bit 20 the TE pin, [18:0] clocks a frame */
#define PP_SYNC_CONFIG_HEIGHT   0x008u
#define PP_SYNC_WRCOUNT         0x00cu
#define PP_VSYNC_INIT_VAL       0x010u
#define PP_SYNC_THRESH          0x018u  /* continue << 16 | start */
#define PP_START_POS            0x01cu
#define PP_RD_PTR_IRQ           0x020u
#define PP_LINE_COUNT           0x02cu
#define PP_AUTOREFRESH          0x030u
#define VSYNC_COUNTER_EN        (1u << 19)
#define VSYNC_HW_TE             (1u << 20)
#define TE_SYNC_HEIGHT          0xfff0u /* (Linux: dpu_encoder_phys_cmd.c) */
#define TE_THRESHOLD            4u
#define CBCR_OFF                (1u << 31)
#define GDSC_POWER_ON           (1u << 31)
#define DISPCC_MDSS_VSYNC_CBCR  0x2024u /* disp_cc_mdss_vsync_clk .halt_reg (dispcc-sdmmagpie.c); SM7150 */
#define TLMM_FUNCTION_MDP_VSYNC 1u      /* GPIO 10, 11, 12: pinctrl-sdmmagpie.c PINGROUP(10, NORTH, mdp_vsync, ...) */
#define AUTOREFRESH_ENABLE      0x80000000u
#define AUTOREFRESH_ON          (AUTOREFRESH_ENABLE | 1u)       /* every pulse */

/*
 * SDE 5.x (sm8150, and the Mi 9T's sm7150 as far as its DT shows: `qcom,sde-intf-size = <0x2b8>' reaches the INTF's tear block) keeps the
 * tear check in the INTF block, not the ping-pong (Android's sde_hw_catalog.c: ping-pong TE only below major 5, SDE_INTF_TE for
 * major 5; sde_hw_intf.c INTF_TEAR_*): the same registers 0x280 above the INTF's base, VSYNC_SEL first. Programmed alongside.
 */
#define INTF_TEAR_MDP_VSYNC_SEL         0x280u
#define INTF_TEAR_TEAR_CHECK_EN         0x284u
#define INTF_TEAR_SYNC_CONFIG_VSYNC     0x288u
#define INTF_TEAR_SYNC_CONFIG_HEIGHT    0x28cu
#define INTF_TEAR_SYNC_WRCOUNT          0x290u
#define INTF_TEAR_VSYNC_INIT_VAL        0x294u
#define INTF_TEAR_SYNC_THRESH           0x29cu
#define INTF_TEAR_START_POS             0x2a0u
#define INTF_TEAR_RD_PTR_IRQ            0x2a4u
#define INTF_TEAR_LINE_COUNT            0x2b0u
#define INTF_TEAR_AUTOREFRESH_CONFIG    0x2b4u

#define HAKIOS_TLMM             tlmm
static vm_offset_t tlmm;
#include "tlmm.h"

void hakios_cmdpanel_init(void);
int hakios_cmdpanel_te_level(void);
bool hakios_cmdpanel_dark(bool dark);
bool hakios_cmdpanel_dark_quiesced(bool dark);
void hakios_cmdpanel_lock(void);
void hakios_cmdpanel_unlock(void);
bool hakios_cmdpanel_is_dark(void);

/*
 * The screen off (backlight.c, fb_dark=1 by default): the autorefresh stopped while the display is dark, restored when it is lit. With it
 * running a command-mode panel is sent a frame at every tear pulse, 60 times a second, from DDR, for a screen nobody sees (the Pixel 4a's
 * dark panel in autorefresh cost 600 mA: docs/PORTING-NOTES.md). Only what this file started or found running is touched: the
 * pingpongs' PP_AUTOREFRESH and the INTF's, each saved as it was and written back as it was. A frame Darwin finishes meanwhile is
 * not sent; the first tear pulse after the restore sends the latest one. Not touched on the way back to the loader: backlight.c's
 * quiesce restores before the loader draws.
 */
static vm_offset_t cp_pp, cp_ib;                /* set once autorefresh is on (panel_autorefresh=1 or 2) */
static uint32_t cp_saved_pp[PP_BLOCKS], cp_saved_ib;
static bool cp_stopped;
static volatile bool cp_dark;                   /* the autorefresh is stopped for the dark screen: nobody else turns it on (adreno.c scanout_kick_ar) */
#define CP_DRAIN_LIMIT_US       30000u
static LCK_GRP_DECLARE(cp_lock_group, "hakios-cmdpanel");
static LCK_MTX_DECLARE(cp_lock, &cp_lock_group);

/* One at a time with the display driver's per-frame kick of the autorefresh (adreno.c): it takes this, reads is_dark(), and writes only when lit. */
void
hakios_cmdpanel_lock(void)
{
	lck_mtx_lock(&cp_lock);
}

void
hakios_cmdpanel_unlock(void)
{
	lck_mtx_unlock(&cp_lock);
}

bool
hakios_cmdpanel_is_dark(void)
{
	return cp_dark;
}


static uint32_t
arg(const char *name, uint32_t fallback)
{
	uint32_t value;

	return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : fallback;
}

/* The TE pin's level (-1: not mapped), for the display driver's check that the panel pulses it. */
int
hakios_cmdpanel_te_level(void)
{
	return tlmm != 0 ? (int) gpio_get(arg("panel_te_pin", 10)) : -1;
}

/* The display block must be powered and its register clock running: read only, nothing turned on here. */
static bool
display_on(const struct hakios_board *board)
{
	vm_offset_t dispcc;
	uint32_t gdsc, ahb, vsync;

	if (board->clocks.dispcc == 0 || board->clocks.dispcc_mdss_gdscr == 0 || board->clocks.dispcc_mdss_ahb_cbcr == 0) {
		hakios_say("cmdpanel: the SoC file has no dispcc offsets: refused\n");
		return false;
	}
	dispcc = ml_io_map(board->clocks.dispcc, 0x4000);
	if (dispcc == 0) {
		return false;
	}
	gdsc = rd(dispcc + board->clocks.dispcc_mdss_gdscr);
	ahb = rd(dispcc + board->clocks.dispcc_mdss_ahb_cbcr);
	vsync = rd(dispcc + DISPCC_MDSS_VSYNC_CBCR);
	hakios_say("cmdpanel: mdss gdsc %#x, ahb clock %#x, vsync clock %#x\n", gdsc, ahb, vsync);
	if (!(gdsc & GDSC_POWER_ON) || (ahb & CBCR_OFF)) {
		hakios_say("cmdpanel: the display block is off or its registers have no clock: refused\n");
		return false;
	}
	if (vsync & CBCR_OFF) {
		hakios_say("cmdpanel: disp_cc_mdss_vsync_clk is off, the tear check could not count: refused\n");
		return false;
	}
	return true;
}

#define TC_WRITE(offset, value) do {                                                                    \
		uint32_t before_ = rd(block + (offset));                                                \
		wr(block + (offset), (value));                                                          \
		hakios_say("cmdpanel: pingpong 0: +%#x %#x -> %#x (read back %#x)\n", (unsigned)(offset), \
		    before_, (uint32_t)(value), rd(block + (offset)));                                  \
	} while (0)

/* Linux's dpu_hw_pp_setup_tearcheck() and enable_tearcheck(), for pingpong 0, with the panel's own numbers. */
static bool
tearcheck_program(const struct hakios_board *board, vm_offset_t block)
{
	uint32_t vdisplay = arg("panel_vdisplay", 2340), vtotal = arg("panel_vtotal", 2488), fps = arg("panel_fps", 60);
	uint32_t hz = arg("panel_vsync_hz", 19200000), pin = arg("panel_te_pin", 10);
	uint32_t count, line[2];

	if (vdisplay == 0 || vtotal < vdisplay || fps == 0 || hz / (vtotal * fps) == 0 || hz / (vtotal * fps) >= (1u << 19)) {
		hakios_say("cmdpanel: implausible panel numbers (%u of %u lines, %u fps, %u Hz): refused\n", vdisplay, vtotal, fps, hz);
		return false;
	}
	if (!display_on(board)) {
		return false;
	}
	count = hz / (vtotal * fps);
	hakios_say("cmdpanel: tear check: %u lines of %u, %u fps, vsync clock %u Hz: %u clocks a frame\n", vdisplay, vtotal, fps, hz,
	    count);
	if (pin != 0) {
		tlmm = ml_io_map(board->pins.tlmm, TLMM_SIZE);
		if (tlmm == 0 || pin >= TLMM_PINS) {
			hakios_say("cmdpanel: the TLMM could not be used for pin %u: refused\n", pin);
			return false;
		}
		uint32_t cfg = rd(GPIO_CFG(pin));

		hakios_say("cmdpanel: TE pin gpio%u: cfg %#x (function %u, pull %u, drive %u mA), level %u\n", pin, cfg, cfg >> 2 & 15,
		    cfg & 3, ((cfg >> 6 & 7) + 1) * 2, gpio_get(pin));
		if ((cfg >> 2 & 15) != TLMM_FUNCTION_MDP_VSYNC) {
			gpio_configure(pin, TLMM_FUNCTION_MDP_VSYNC, PULL_DOWN, 2, false);
			__asm__ volatile ("dsb sy" ::: "memory");
			hakios_say("cmdpanel: TE pin gpio%u: cfg %#x -> %#x\n", pin, cfg, rd(GPIO_CFG(pin)));
		}
	}
	TC_WRITE(PP_SYNC_CONFIG_VSYNC, VSYNC_COUNTER_EN | (pin != 0 ? VSYNC_HW_TE : 0) | count);
	TC_WRITE(PP_SYNC_CONFIG_HEIGHT, TE_SYNC_HEIGHT);
	TC_WRITE(PP_VSYNC_INIT_VAL, vdisplay);
	TC_WRITE(PP_RD_PTR_IRQ, vdisplay + 1);
	TC_WRITE(PP_START_POS, vdisplay);
	TC_WRITE(PP_SYNC_THRESH, TE_THRESHOLD << 16 | TE_THRESHOLD);
	TC_WRITE(PP_SYNC_WRCOUNT, vdisplay + TE_THRESHOLD + 1);
	TC_WRITE(PP_TEAR_CHECK_EN, 1);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (board->display.intf != 0) {
		vm_offset_t ib = ml_io_map(board->display.intf, 0x300);

		if (ib != 0) {
			uint32_t vsync = VSYNC_COUNTER_EN | (pin != 0 ? VSYNC_HW_TE : 0) | count;

			wr(ib + INTF_TEAR_MDP_VSYNC_SEL, 0);    /* (qcom,panel-te-source = <0>: VSYNC0, the TE pin) */
			wr(ib + INTF_TEAR_SYNC_CONFIG_VSYNC, vsync);
			wr(ib + INTF_TEAR_SYNC_CONFIG_HEIGHT, TE_SYNC_HEIGHT);
			wr(ib + INTF_TEAR_VSYNC_INIT_VAL, vdisplay);
			wr(ib + INTF_TEAR_RD_PTR_IRQ, vdisplay + 1);
			wr(ib + INTF_TEAR_START_POS, vdisplay);
			wr(ib + INTF_TEAR_SYNC_THRESH, TE_THRESHOLD << 16 | TE_THRESHOLD);
			wr(ib + INTF_TEAR_SYNC_WRCOUNT, vdisplay + TE_THRESHOLD + 1);
			wr(ib + INTF_TEAR_TEAR_CHECK_EN, 1);
			wr(ib + INTF_TEAR_AUTOREFRESH_CONFIG, AUTOREFRESH_ON);
			__asm__ volatile ("dsb sy" ::: "memory");
			hakios_say("cmdpanel: intf tear check (INTF block %#x +0x280): vsync_sel %#x en %#x cfg %#x height %#x init %#x rd_ptr %#x "
			    "autorefresh %#x line %u\n", board->display.intf, rd(ib + INTF_TEAR_MDP_VSYNC_SEL), rd(ib + INTF_TEAR_TEAR_CHECK_EN),
			    rd(ib + INTF_TEAR_SYNC_CONFIG_VSYNC), rd(ib + INTF_TEAR_SYNC_CONFIG_HEIGHT), rd(ib + INTF_TEAR_VSYNC_INIT_VAL),
			    rd(ib + INTF_TEAR_RD_PTR_IRQ), rd(ib + INTF_TEAR_AUTOREFRESH_CONFIG), rd(ib + INTF_TEAR_LINE_COUNT));
		}
	}
	line[0] = rd(block + PP_LINE_COUNT);
	spin_us(5000);
	line[1] = rd(block + PP_LINE_COUNT);
	hakios_say("cmdpanel: tear check on: its line counter %u, 5 ms later %u%s\n", line[0], line[1],
	    line[0] != line[1] ? " (COUNTING)" : " (STILL: no counting, no TE pulses seen)");
	return (rd(block + PP_TEAR_CHECK_EN) & 1u) != 0;
}

void
hakios_cmdpanel_init(void)
{
	int32_t level = 0;
	const struct hakios_board *board;
	vm_offset_t pp;
	unsigned found = 0;

	if (!PE_parse_boot_argn("panel_autorefresh", &level, sizeof(level)) || level == 0) {
		return;
	}
	board = hakios_board();
	if (board == NULL || board->display.pingpong == 0) {
		hakios_say("cmdpanel: no display { pingpong } in this board's SoC file: nothing done\n");
		return;
	}
	pp = ml_io_map(board->display.pingpong, PP_BLOCKS * PP_STRIDE);
	if (pp == 0) {
		hakios_say("cmdpanel: the pingpong blocks at %#x could not be mapped\n", board->display.pingpong);
		return;
	}
	if (level == 2) {
		/* (read first: a loader that left tear checks on is not touched) */
		bool any = false;

		for (unsigned n = 0; n < PP_BLOCKS; n++) {
			any = any || (rd(pp + n * PP_STRIDE + PP_TEAR_CHECK_EN) & 1u);
		}
		if (any) {
			hakios_say("cmdpanel: a tear check is on already: not programmed\n");
		} else if (!tearcheck_program(board, pp)) {
			hakios_say("cmdpanel: the tear check was not turned on: nothing more done\n");
			return;
		}
	}
	for (unsigned n = 0; n < PP_BLOCKS; n++) {
		vm_offset_t block = pp + n * PP_STRIDE;
		uint32_t was, now;

		if (!(rd(block + PP_TEAR_CHECK_EN) & 1u)) {
			continue;       /* not driving a command-mode panel */
		}
		found++;
		was = rd(block + PP_AUTOREFRESH);
		if (level > 0 && !(was & AUTOREFRESH_ENABLE)) {
			wr(block + PP_AUTOREFRESH, AUTOREFRESH_ON);
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		now = rd(block + PP_AUTOREFRESH);
		hakios_say("cmdpanel: pingpong %u: autorefresh %#x -> %#x%s\n", n, was, now,
		    level < 0 ? " (a look)" : (now & AUTOREFRESH_ENABLE) ? "" : " (DID NOT TAKE: the screen will not follow)");
	}
	if (found != 0 && level > 0) {
		cp_pp = pp;
		cp_ib = board->display.intf != 0 ? ml_io_map(board->display.intf, 0x300) : 0;
	}
	if (found == 0) {
		hakios_say("cmdpanel: no pingpong does tear checks: the panel was not left in command mode, nothing done\n");
	}
}

static bool cp_set_dark(bool dark);

bool
hakios_cmdpanel_dark(bool dark)
{
	bool result;

	if (cp_pp == 0) {
		return false;
	}
	lck_mtx_lock(&cp_lock);
	result = cp_set_dark(dark);
	lck_mtx_unlock(&cp_lock);
	return result;
}

/*
 * The same on the way back to the loader (hakios_backlight_quiesce, from the CPU signal with preemption off and the
 * other CPUs stopped): no lock can be taken there, and nothing else can hold it any more. Taking cp_lock there
 * panicked ("Attempt to take mutex with preemption disabled", davinci 2026-12-13, a run that ended dark).
 */
bool
hakios_cmdpanel_dark_quiesced(bool dark)
{
	if (cp_pp == 0) {
		return false;
	}
	return cp_set_dark(dark);
}

static bool
cp_set_dark(bool dark)
{
	if (dark) {
		bool any = false;

		if (cp_stopped) {
			return true;
		}
		for (unsigned n = 0; n < PP_BLOCKS; n++) {
			vm_offset_t block = cp_pp + n * PP_STRIDE;

			cp_saved_pp[n] = 0;
			if ((rd(block + PP_TEAR_CHECK_EN) & 1u) && (rd(block + PP_AUTOREFRESH) & AUTOREFRESH_ENABLE)) {
				cp_saved_pp[n] = rd(block + PP_AUTOREFRESH);
				wr(block + PP_AUTOREFRESH, 0);
				any = true;
			}
		}
		cp_saved_ib = 0;
		if (cp_ib != 0 && (rd(cp_ib + INTF_TEAR_AUTOREFRESH_CONFIG) & AUTOREFRESH_ENABLE)) {
			cp_saved_ib = rd(cp_ib + INTF_TEAR_AUTOREFRESH_CONFIG);
			wr(cp_ib + INTF_TEAR_AUTOREFRESH_CONFIG, 0);
			any = true;
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		if (cp_saved_ib != 0) {
			/* (a transfer that began is let end, as scanout_kick_ar does before it touches the autorefresh) */
			const uint32_t vdisplay = arg("panel_vdisplay", 2340);
			uint32_t line, waited = 0;

			while ((line = rd(cp_ib + INTF_TEAR_LINE_COUNT) & 0xffff) > 0 && line < vdisplay && waited < CP_DRAIN_LIMIT_US) {
				spin_us(50);
				waited += 50;
			}
		}
		cp_stopped = any;
		cp_dark = any;
		return any;
	}
	if (!cp_stopped) {
		return true;
	}
	for (unsigned n = 0; n < PP_BLOCKS; n++) {
		if (cp_saved_pp[n] != 0) {
			wr(cp_pp + n * PP_STRIDE + PP_AUTOREFRESH, cp_saved_pp[n]);
		}
	}
	if (cp_saved_ib != 0) {
		wr(cp_ib + INTF_TEAR_AUTOREFRESH_CONFIG, cp_saved_ib);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	cp_stopped = false;
	cp_dark = false;
	return true;
}

/* As early as the device tree is there: the console's first lines are on the screen only once this has run. */
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_cmdpanel_init);
