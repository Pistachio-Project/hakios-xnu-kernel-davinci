/*
 * Power measured on the cable. Every run of this phone is on USB, where the charger supplies the system and the
 * battery's current says nothing about what the phone draws. chg_hold=1 suspends the PM6150 charger's USB input
 * (SMB5 USBIN_CMD_IL, bit 0 USBIN_SUSPEND, which is what Linux's smblib_set_usb_suspend() writes): the battery then
 * supplies the whole system, and the fuel gauge's current is the phone's power. The cable stays connected for the
 * data (fastboot and the log's return): only the power path through the charger is opened.
 *
 * The one register this file writes: USBIN + 0x40 (read, bit 0 changed, written back). Nothing else of the charger is
 * touched (no limit, no battery-FET bit, no charging configuration). battery_pmic.c, which reads the gauge, stays read
 * only: it hands each 5 s window's averages to hakios_chg_hold_window() below, and this file does the rest.
 *
 * Boot-args:
 *   chg_hold=1             hold the USB input once the run has settled and the battery is fit (below), log the power
 *                          every window and a summary of the screen-on and screen-off averages. 0 (default): nothing.
 *   chg_hold=2             the log and the summary only, the charger untouched (the battery's current is then NOT the
 *                          system's power: the lines say so)
 *   chg_hold_delay_s=N     seconds after the first window before the hold is taken (default 30: the boot's own burst first)
 *   chg_hold_s=N           the longest the hold may last (default 1800, 60 to 7200), then it is given back
 *   chg_hold_min_soc=N     given back below this charge in percent (default 15); not taken below N + 5
 *   chg_hold_min_mv=N      ... and when the battery's voltage under load falls to this (default 3450)
 *   chg_hold_temp_dc=N     ... and when the battery's best known temperature (tenths of a degree, default 450) is reached
 *   chg_hold_hot_dc=N      ... and when the hottest sensor of thermal.c is at this (default 650: under its trip at 700)
 *   chg_hold_settle=N      windows left out of the screen on / off averages after the screen changed (default 1)
 *
 * Given back, with the read-back said: at the end of the hold, at every one of the conditions above, when the cable is
 * pulled, and at the run's end whatever the reason (hakios_chg_hold_quiesce(), loader_return.c). Once given back the
 * hold is not taken again in the same run. The one thing that cannot be done is to give it back if this kernel hangs
 * with the hold taken: the bit stays in the PMIC until it is reset or Android's charger driver (which starts by setting
 * its own suspend state) runs; the phone then runs on the battery until a long power-button press, and chg_hold_s and
 * the checks bound a run that is alive.
 *
 * Sign: battery_pmic.c's current is the gauge's, positive while the battery DISCHARGES ("I=.. mA (discharge +)"; what
 * iOS is told is the negative of it, Linux's way). With the hold confirmed (the charger reads the input as suspended) the
 * battery can only be discharging, so the first settled windows say which way the gauge reads: if they come out
 * negative the sign used for the power is turned round, and the line says so.
 *
 * Lines (every window, 5 s):
 *   power: I=312 mA (battery supplies all), V=4012 mV, P=1252 mW, screen on, avg over 5.0 s
 *   power: I=-480 mA (USB input NOT held: the battery's current only, not the system's power), ...
 * and every 30 s, at the end of the hold and at the run's end:
 *   power: summary: screen on 1252 mW (12 windows, 60 s), screen off 214 mW (6 windows, 30 s); held 95 s
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(true)

#include "mmio.h"
#include "spmi.h"
#include "time.h"

#define REG_TYPE                0x04
#define USBIN_CMD_IL            0x40
#define USBIN_SUSPEND_BIT       0x01
#define DCDC_PATH               0x0B            /* POWER_PATH_STATUS */
#define PATH_USBIN_SUSPENDED    0x40

#define LOG_WINDOWS_SUMMARY     6               /* a summary every 30 s */

extern uint32_t hakios_backlight_power(uint32_t *changes);      /* backlight.c: hw.backlight.power, and how many times it changed */
extern int32_t hakios_thermal_hottest(void);                    /* thermal.c: tenths of a degree, <= -2000: not read */

static struct {
	uint32_t mode;                  /* chg_hold: 0 off, 1 holds, 2 looks */
	bool ready;                     /* the channels are found and the write channel is ours */
	struct hakios_spmi arb;
	uint32_t usb_ch, dcdc_ch;
	vm_offset_t usb_w;              /* the write channel of USBIN */
	bool held;
	const char *releasing;          /* a release that did not take: tried again at every window */
	bool done;                      /* given back (or refused) for the run: not taken again */
	bool leaving;
	const char *why_not;            /* shown in the lines while not held */
	uint32_t delay_s, max_s, min_soc, min_mv, temp_dc, hot_dc, settle;
	uint64_t first_ms, held_since_ms;
	int sign;                       /* +1: the gauge's positive current is discharge (battery_pmic.c's convention) */
	bool sign_checked;
	int settle_left;                /* windows still left out of the averages */
	uint32_t last_changes;
	bool seen_window;
	/* the averages: mW times milliseconds, and the milliseconds, by screen state */
	long long mws[2];               /* [0] screen off, [1] on */
	uint64_t ms[2];
	unsigned windows[2];
	unsigned since_summary;
	uint64_t held_ms;
} h = { .sign = 1 };

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/*
 * The bus: taken as everyone does, except on the way back to the loader (`leaving`: interrupts off, the other processors stopped, one of
 * which may have been stopped holding it): then tried for 50 ms, spinning, and used without it if it never comes free.
 */
static bool
bus_take(void)
{
	if (!h.leaving) {
		hakios_spmi_lock();
		return true;
	}
	for (unsigned i = 0; i < 50; i++) {
		if (hakios_spmi_trylock()) {
			return true;
		}
		spin_us(1000);
	}
	return false;
}

static const char *
chg_get(uint32_t channel, uint8_t reg, uint8_t *value)
{
	const char *problem;
	bool locked = bus_take();

	problem = hakios_spmi_read(hakios_spmi_observer(&h.arb, channel), reg, value, 1);
	if (locked) {
		hakios_spmi_unlock();
	}
	return problem;
}

/* The one write: USBIN_CMD_IL's suspend bit, the other bits as they were. */
static const char *
suspend_write(bool suspend)
{
	uint8_t cmd;
	const char *problem;
	bool locked = bus_take();

	problem = hakios_spmi_read(hakios_spmi_observer(&h.arb, h.usb_ch), USBIN_CMD_IL, &cmd, 1);
	if (problem == NULL) {
		cmd = (uint8_t)(suspend ? (cmd | USBIN_SUSPEND_BIT) : (cmd & ~USBIN_SUSPEND_BIT));
		problem = hakios_spmi_write(h.usb_w, USBIN_CMD_IL, cmd);
	}
	if (locked) {
		hakios_spmi_unlock();
	}
	return problem;
}

/* what the charger says: the command bit and the power path's suspended flag. false: unreadable */
static bool
suspend_state(bool *cmd_bit, bool *path_suspended)
{
	uint8_t cmd, path;

	if (chg_get(h.usb_ch, USBIN_CMD_IL, &cmd) != NULL || chg_get(h.dcdc_ch, DCDC_PATH, &path) != NULL) {
		return false;
	}
	*cmd_bit = (cmd & USBIN_SUSPEND_BIT) != 0;
	*path_suspended = (path & PATH_USBIN_SUSPENDED) != 0;
	return true;
}

static void
summary(const char *when)
{
	const unsigned on = 1, off = 0;

	say("power: summary (%s): screen on %lld mW (%u windows, %llu s), screen off %lld mW (%u windows, %llu s); held %llu s%s\n", when,
	    h.ms[on] ? h.mws[on] / (long long)h.ms[on] : 0, h.windows[on], h.ms[on] / 1000,
	    h.ms[off] ? h.mws[off] / (long long)h.ms[off] : 0, h.windows[off], h.ms[off] / 1000,
	    (h.held_ms + (h.held ? now_ms() - h.held_since_ms : 0)) / 1000,
	    h.mode == 2 ? " (chg_hold=2: not held, no averages)" : "");
}

/*
 * Give the input back: written, read back, tried `tries` times. Only a read-back that shows the bit clear counts: a write that failed, or
 * a bit that is still set, leaves the hold marked as held (with the reason in h.releasing) and every later window tries again, the guards
 * going on running. True when it is given back.
 */
static bool
release(const char *why, unsigned tries)
{
	bool cmd = true, path = true, read_ok = false;
	const char *problem = NULL;
	uint64_t held;

	if (!h.held) {
		return true;
	}
	for (unsigned t = 0; t < tries; t++) {
		problem = suspend_write(false);
		read_ok = suspend_state(&cmd, &path);
		if (problem == NULL && read_ok && !cmd) {
			break;
		}
		if (t + 1 < tries) {
			if (h.leaving) {
				spin_us(5000);
			} else {
				delay_for_interval(5, NSEC_PER_MSEC);
			}
		}
	}
	held = now_ms() - h.held_since_ms;
	if (problem != NULL || !read_ok || cmd) {
		h.releasing = why;
		say("chg_hold: USB input NOT given back (%s): write %s, read-back %s (suspend bit %d, power path suspended %d): tried %u times, "
		    "tried again at the next window\n", why, problem == NULL ? "done" : problem, read_ok ? "ok" : "FAILED", cmd, path, tries);
		return false;
	}
	h.held_ms += held;
	h.held = false;
	h.done = true;
	h.releasing = NULL;
	h.why_not = why;
	say("chg_hold: USB input given back (%s) after %llu s: write done, charger reads suspend bit %d, power path suspended %d%s\n", why,
	    held / 1000, cmd, path, path ? " (the path flag follows the bit a moment later)" : " (charging again)");
	return true;
}

static void
take(int soc_tenths)
{
	bool cmd = false, path = false;
	const char *problem = suspend_write(true);

	if (problem != NULL) {
		say("chg_hold: the write to USBIN_CMD_IL failed (%s): the USB input is not held\n", problem);
		h.done = true;
		h.why_not = "the write failed";
		return;
	}
	delay_for_interval(50, NSEC_PER_MSEC);
	if (!suspend_state(&cmd, &path) || !cmd) {
		say("chg_hold: USBIN_CMD_IL's suspend bit did not stay set (read-back %s): giving up the hold\n",
		    suspend_state(&cmd, &path) ? "bit clear" : "failed");
		(void)suspend_write(false);
		h.done = true;
		h.why_not = "the bit did not stay";
		return;
	}
	h.held = true;
	h.held_since_ms = now_ms();
	h.settle_left = 1;      /* the window the switch happened in is a mixture */
	h.sign_checked = false;
	say("chg_hold: USB input SUSPENDED at %d.%d%% (suspend bit %d, power path says suspended %d): the battery supplies the whole system; "
	    "the cable stays for the data\n", soc_tenths / 10, soc_tenths % 10, cmd, path);
}

/*
 * One window of battery_pmic.c's (about 5 s): the averages of the gauge's voltage (microvolts) and current (microamperes, positive
 * = the battery discharges), how long the window was, the charge in tenths of a percent, the best known temperature in tenths of a
 * degree and whether the cable is plugged in.
 */
void hakios_chg_hold_window(int avg_uv, int avg_ua, unsigned window_ms, int soc_tenths, int t_dc, bool plugged);
void
hakios_chg_hold_window(int avg_uv, int avg_ua, unsigned window_ms, int soc_tenths, int t_dc, bool plugged)
{
	uint32_t changes = 0, power;
	const bool screen_on = (power = hakios_backlight_power(&changes)) != 0;
	const uint64_t now = now_ms();
	int i_ma, v_mv, p_mw;
	bool mixed;
	char what[96];

	if (h.mode == 0 || !h.ready || h.leaving) {
		return;
	}
	if (!h.seen_window) {
		h.seen_window = true;
		h.first_ms = now;
		h.last_changes = changes;
	}
	mixed = changes != h.last_changes;
	h.last_changes = changes;
	if (mixed) {
		h.settle_left = (int)h.settle + 1;      /* this window and the ones after it, left out */
	}
	/* what ends the hold */
	if (h.held) {
		int32_t hot = hakios_thermal_hottest();
		const char *why = NULL;

		if (soc_tenths < (int)h.min_soc * 10) {
			why = "the battery is low";
		} else if (avg_uv / 1000 < (int)h.min_mv) {
			why = "the battery's voltage is low";
		} else if (t_dc >= (int)h.temp_dc) {
			why = "the battery is hot";
		} else if (hot > -2000 && hot >= (int32_t)h.hot_dc) {
			why = "the phone is hot (thermal.c)";
		} else if (!plugged) {
			why = "the cable was pulled";
		} else if (now - h.held_since_ms >= (uint64_t)h.max_s * 1000) {
			why = "chg_hold_s reached";
		}
		if (h.releasing != NULL) {
			(void)release(h.releasing, 3);
		} else if (why != NULL) {
			summary("end of the hold");
			(void)release(why, 3);
		}
	} else if (h.mode == 1 && !h.done && plugged && now - h.first_ms >= (uint64_t)h.delay_s * 1000) {
		if (soc_tenths >= (int)(h.min_soc + 5) * 10 && t_dc < (int)h.temp_dc) {
			take(soc_tenths);
		} else {
			say("chg_hold: not taken: charge %d.%d%% (needs %u%%), battery %d.%d C (under %u.%u C)\n", soc_tenths / 10, soc_tenths % 10,
			    h.min_soc + 5, t_dc / 10, t_dc < 0 ? -t_dc % 10 : t_dc % 10, h.temp_dc / 10, h.temp_dc % 10);
			h.done = true;
			h.why_not = "battery not fit";
		}
	}
	/* the gauge's current, the sign confirmed once the hold is settled (the battery can only discharge then) */
	i_ma = avg_ua / 1000 * h.sign;
	if (h.held && h.settle_left == 0 && !h.sign_checked) {
		bool cmd = false, path = false;

		if (suspend_state(&cmd, &path) && cmd && path) {
			h.sign_checked = true;
			if (i_ma <= -30) {
				h.sign = -h.sign;
				i_ma = -i_ma;
				say("chg_hold: SIGN CHECK: with the USB input suspended the gauge's current reads %d mA, so for this gauge a positive "
				    "number is CHARGE here, not discharge: the sign used for the power is turned round (battery_pmic.c's \"I=\" "
				    "lines keep the gauge's own)\n", -i_ma);
			} else if (i_ma >= 30) {
				say("chg_hold: sign check: with the USB input suspended the current reads %d mA: positive is discharge, as "
				    "battery_pmic.c says (I=.. mA (discharge +))\n", i_ma);
			} else {
				say("chg_hold: sign check: the current is %d mA with the input suspended: too small to tell the sign yet\n", i_ma);
				h.sign_checked = false;
			}
		}
	}
	v_mv = avg_uv / 1000;
	p_mw = (int)((long long)avg_uv * avg_ua * h.sign / 1000000000ll);
	if (h.held) {
		snprintf(what, sizeof(what), "battery supplies all");
	} else {
		snprintf(what, sizeof(what), "USB input NOT held (%s): the battery's current only, not the system's power",
		    h.mode == 2 ? "chg_hold=2" : h.why_not != NULL ? h.why_not : "not yet");
	}
	say("power: I=%d mA (%s), V=%d mV, P=%d mW, screen %s%s, avg over %u.%u s%s\n", i_ma, what, v_mv, p_mw, screen_on ? "on" : "off",
	    power == 2 ? " (dimmed)" : "", window_ms / 1000, window_ms / 100 % 10,
	    h.held && h.settle_left > 0 ? " (settling: not in the averages)" : "");
	if (h.held) {
		if (h.settle_left > 0) {
			h.settle_left--;
		} else {
			const unsigned s = screen_on ? 1 : 0;

			h.mws[s] += (long long)p_mw * window_ms;
			h.ms[s] += window_ms;
			h.windows[s]++;
		}
		if (++h.since_summary >= LOG_WINDOWS_SUMMARY) {
			h.since_summary = 0;
			summary("so far");
		}
	}
}

/* At the run's end (loader_return.c, interrupts off, the other processors stopped) and on a panic's way out: the input given back. */
void hakios_chg_hold_quiesce(void);
void
hakios_chg_hold_quiesce(void)
{
	h.leaving = true;
	if (h.held) {
		summary("at the run's end");
		(void)release("the run's end", 6);
	} else if (h.mode != 0 && h.ready && (h.windows[0] + h.windows[1]) != 0) {
		summary("at the run's end");
	}
}

static bool
find_channel(const char *what, uint16_t id, uint32_t *channel, bool write)
{
	bool found = false;

	for (uint32_t n = 0; n < h.arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&h.arb, n)) != id) {
			continue;
		}
		if (!found || hakios_spmi_channel_owner(&h.arb, n) == h.arb.system) {
			found = true;
			*channel = n;
		}
	}
	if (!found) {
		say("chg_hold: no channel of the arbiter is %s (slave %u, registers %#x)\n", what, id >> 8, (id & 0xff) << 8);
		return false;
	}
	if (write && hakios_spmi_channel_owner(&h.arb, *channel) != h.arb.system) {
		say("chg_hold: %s's channel %u is not ours to write through (owner %u, we are %u): chg_hold off\n", what, *channel,
		    hakios_spmi_channel_owner(&h.arb, *channel), h.arb.system);
		return false;
	}
	return true;
}

/* Called by battery_pmic.c once its charger blocks are found and read (a board with no SMB5 charger never gets here). */
void hakios_chg_hold_init(void);
void
hakios_chg_hold_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t mode = 0, value;
	uint8_t kind, cmd;
	bool cmd_bit, path;

	PE_parse_boot_argn("chg_hold", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	h.mode = mode > 2 ? 1 : mode;
	h.delay_s = 30;
	h.max_s = 1800;
	h.min_soc = 15;
	h.min_mv = 3450;
	h.temp_dc = 450;
	h.hot_dc = 650;
	h.settle = 1;
	if (PE_parse_boot_argn("chg_hold_delay_s", &value, sizeof(value)) && value <= 3600) {
		h.delay_s = value;
	}
	if (PE_parse_boot_argn("chg_hold_s", &value, sizeof(value)) && value >= 60 && value <= 7200) {
		h.max_s = value;
	}
	if (PE_parse_boot_argn("chg_hold_min_soc", &value, sizeof(value)) && value >= 5 && value <= 90) {
		h.min_soc = value;
	}
	if (PE_parse_boot_argn("chg_hold_min_mv", &value, sizeof(value)) && value >= 3000 && value <= 4200) {
		h.min_mv = value;
	}
	if (PE_parse_boot_argn("chg_hold_temp_dc", &value, sizeof(value)) && value >= 200 && value <= 600) {
		h.temp_dc = value;
	}
	if (PE_parse_boot_argn("chg_hold_hot_dc", &value, sizeof(value)) && value >= 300 && value <= 900) {
		h.hot_dc = value;
	}
	if (PE_parse_boot_argn("chg_hold_settle", &value, sizeof(value)) && value <= 6) {
		h.settle = value;
	}
	if (board == NULL || board->charger.base == 0 || !hakios_spmi_map(&h.arb)) {
		say("chg_hold: no charger { } or no PMIC arbiter for this board: off\n");
		h.mode = 0;
		return;
	}
	/* USBIN is the charger base + 3, DCDC + 1 (battery_pmic.c's enum) */
	if (!find_channel("the SMB5 USBIN block", (uint16_t)(board->charger.base + 3), &h.usb_ch, h.mode == 1) ||
	    !find_channel("the SMB5 DCDC block", (uint16_t)(board->charger.base + 1), &h.dcdc_ch, false)) {
		h.mode = 0;
		return;
	}
	if (chg_get(h.usb_ch, REG_TYPE, &kind) != NULL || kind == 0x00 || kind == 0xff || chg_get(h.usb_ch, USBIN_CMD_IL, &cmd) != NULL ||
	    !suspend_state(&cmd_bit, &path)) {
		say("chg_hold: the USBIN block does not answer as an SMB5's: off\n");
		h.mode = 0;
		return;
	}
	if (h.mode == 1 || cmd_bit || path) {
		const bool ours = hakios_spmi_channel_owner(&h.arb, h.usb_ch) == h.arb.system;

		h.usb_w = ours ? hakios_spmi_map_write(&h.arb, h.usb_ch) : 0;
		if (h.mode == 1 && h.usb_w == 0) {
			say("chg_hold: this board's SoC file does not say where the arbiter's write channels are: looking only\n");
			h.mode = 2;
		}
	}
	if (cmd_bit || path) {
		/*
		 * Suspended before this run began: on this phone only chg_hold sets it, so a run that hung with the hold taken and a warm reset
		 * left it (Android's charger driver clears it at its own probe; nothing here would). Cleared, so that no run is left on the battery.
		 */
		bool again_cmd = true, again_path = true;
		const char *problem = h.usb_w != 0 ? suspend_write(false) : "no write channel";

		delay_for_interval(50, NSEC_PER_MSEC);
		(void)suspend_state(&again_cmd, &again_path);
		say("chg_hold: the USB input was SUSPENDED when this run began (cmd %d, path %d: a run that hung with the hold taken?): cleared, write %s, "
		    "now suspend bit %d, path %d\n", cmd_bit, path, problem == NULL ? "done" : problem, again_cmd, again_path);
		cmd_bit = again_cmd;
		path = again_path;
	}
	h.ready = true;
	say("chg_hold=%u: %s; after %u s, %u%% battery, %u.%u C, thermal %u.%u C, %u s at most; USBIN type %#x, cmd %#x, suspended %d. "
	    "Gauge sign: battery_pmic.c reads discharge as positive\n", mode, h.mode == 1 ? "the USB input will be suspended, the battery supplies "
	    "the system, and it is given back at every limit and at the run's end" : "looking only, the charger is not touched", h.delay_s,
	    h.min_soc, h.temp_dc / 10, h.temp_dc % 10, h.hot_dc / 10, h.hot_dc % 10, h.max_s, kind, cmd, path);
}
