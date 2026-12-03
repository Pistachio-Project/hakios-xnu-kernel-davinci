/*
 * The SM7150's video engine ("Venus", VPU5/IRIS1, HFI generation 1): Qualcomm's hardware H.264/HEVC decoder of the
 * Pixel 4a. Brought up in steps, as the audio DSP was (sm7150_adsp.c); boot-arg venus=N runs steps 1 to N once, about
 * venus_delay seconds after the kernel starts (default 60: after the modem and the audio DSP), and says what each did.
 *
 *   1  PROBE   read only: the GCC video clocks, the SMMU's stream matches for the video SIDs (0x1080 mask 0x60), the
 *              MM2/MM3 BCMs in cmd-db; the video clock controller only when its AHB clock is on.
 *   2  POWER   MM2 + MM3 bandwidth, gcc_video_ahb (HW_CTL cleared) and gcc_video_axi, video PLL0 at 480 MHz (L 0x19, or
 *              0x14 where the efuse disables multipipe), the iris clock 240 MHz, GDSCs mvsc and mvs0, the branch clocks;
 *              the wrapper's HW version read; then everything off again in the opposite order.
 *   (3 firmware through TrustZone, PAS 9; 4 the HFI queues and SYS_INIT: not written yet)
 *
 * The register facts and the order are Yofuness/ios-sunfish's (MIT; phone/wifi/venus_core.c, docs/features/video.md:
 * the iOS 16.5 port of this phone, which decoded H.264 and HEVC with it), there from downstream msm-4.14's
 * videocc-sdmmagpie.c and msm_vidc venus_hfi.c. Their rules against hard resets are kept as code: no access to the
 * video clock controller while gcc_video_ahb is off, none to the core unless every clock and GDSC it needs is on, no
 * MX/CX vote.
 */
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "board.h"
#include "mmio.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern kern_return_t thread_terminate(thread_t);
extern int hakios_rpmh_bcm_votes(const char *const *names, unsigned n, uint32_t vote);       /* sm7150_rpmh.c */

/* the global clock controller's video clocks */
#define GCC_BASE                0x00100000u
#define GCC_SIZE                0x000f0000u
#define GCC_VIDEO_AHB           0xb004u         /* gcc_video_ahb_clk: the video clock controller's and the GDSCs' parent */
#define GCC_VIDEO_AXI           0xb01cu
#define GCC_VIDEO_XO            0xb028u         /* read only */
#define GCC_TBU_SF_VOTE         0x7d044u        /* hlos1 vote of mnoc_sf_0_tbu, which carries SIDs 0x1000-0x13ff: read only */
#define GCC_HW_CTL              (1u << 1)
#define EFUSE_VIDEO             0x00786018u     /* bit 10: multipipe disabled (PLL L 0x14) */
#define EFUSE_NO_MPIPE          (1u << 10)

/* the video clock controller (videocc-sdmmagpie.c) */
#define VCC_BASE                0x0ab00000u
#define VCC_SIZE                0x1000u         /* registers up to 0xb94 */
#define PLL0                    0x42cu          /* Fabia */
#define PLL_MODE                (PLL0 + 0x00)
#define PLL_L                   (PLL0 + 0x04)
#define PLL_USER                (PLL0 + 0x0c)
#define PLL_USER_U              (PLL0 + 0x10)
#define PLL_CONFIG              (PLL0 + 0x14)
#define PLL_CONFIG_U            (PLL0 + 0x18)
#define PLL_TEST_U              (PLL0 + 0x20)
#define PLL_OPMODE              (PLL0 + 0x2c)
#define PLL_OUTCTRL             (1u << 0)
#define PLL_RESET_N             (1u << 2)
#define PLL_VOTE_FSM            (1u << 20)
#define PLL_UPDATE_BYPASS       (1u << 23)
#define PLL_LOCK                (1u << 31)
#define PLL_RUN                 1u
#define PLL_OUTPUTS             7u
#define IRIS_RCG                0x7f0u          /* video_cc_iris_clk_src; PLL0 main is source 1 */
#define IRIS_CFG                (IRIS_RCG + 4)
#define GDSC_MVSC               0x814u
#define GDSC_MVS0               0x874u
#define GDSC_MVS1               0x8b4u          /* CVP: not used */
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_HW_CONTROL         (1u << 1)
#define GDSC_PWR_ON             (1u << 31)
#define CBCR_EN                 (1u << 0)
#define CLK_OFF                 (1u << 31)
#define VIDEO_CC_XO             0x984u          /* critical: read only */

/* the core and its wrapper */
#define CORE_BASE               0x0aa00000u
#define CORE_SIZE               0x000e4000u
#define WRAP_HW_VERSION         0xe0000u

/* the application processors' SMMU: read only here */
#define SMMU_BASE               0x15000000u
#define SMMU_SMR(i)             (0x800u + 4 * (i))
#define SMMU_S2CR(i)            (0xc00u + 4 * (i))

struct branch {
	const char *name;
	uint32_t offset;
	bool voted;             /* BRANCH_VOTED in videocc-sdmmagpie.c: no CLK_OFF wait when it is turned off */
};

/* turned on in this order, off in the opposite one; the CVP's (mvs1) are left alone */
static const struct branch branches[] = {
	{ "mvsc_ctl_axi", 0x9cc, false },
	{ "mvs0_axi", 0x9ec, false },
	{ "mvsc_core", 0x850, false },
	{ "mvs0_core", 0x890, true },
	{ "venus_ahb", 0xa6c, false },
	{ "iris_ahb", 0x8f4, true },
};
#define BRANCHES (sizeof(branches) / sizeof(branches[0]))

static const char *const bcms[] = { "MM3", "MM2" };
#define BCM_ON_VOTE             1u              /* the least bandwidth that is a vote (Yofuness's x = y = 1) */

static vm_offset_t gcc, vcc, core, efuse, smmu;
static bool ahb_hw_ctl_was;

static void say(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	char line[256];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	printf("%s", line);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, 1000 * 1000);
}

static bool
ahb_on(void)
{
	return !(rd(gcc + GCC_VIDEO_AHB) & CLK_OFF);
}

/* the video clock controller, only while gcc_video_ahb runs (an access with it off hangs the bus) */
static bool
vcc_rd(uint32_t offset, uint32_t *value)
{
	if (!ahb_on()) {
		say("venus: STOP: gcc_video_ahb is off (%#010x): the video clock controller is not read\n", rd(gcc + GCC_VIDEO_AHB));
		return false;
	}
	*value = rd(vcc + offset);
	return true;
}

static bool
vcc_update(uint32_t offset, uint32_t mask, uint32_t value)
{
	uint32_t old;

	if (!vcc_rd(offset, &old)) {
		return false;
	}
	wr(vcc + offset, (old & ~mask) | (value & mask));
	return true;
}

/* waits up to `ms` for (register & mask) == want; false on a timeout or when the AHB clock stopped */
static bool
vcc_wait(uint32_t offset, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint32_t value = 0;

	for (uint32_t i = 0; i <= ms * 10; i++) {
		if (!vcc_rd(offset, &value)) {
			return false;
		}
		if ((value & mask) == want) {
			return true;
		}
		delay(100);
	}
	return false;
}

/* everything the core's registers need, on */
static bool
core_ok(void)
{
	uint32_t v;

	if (!ahb_on() || (rd(gcc + GCC_VIDEO_AXI) & CLK_OFF)) {
		return false;
	}
	if (!vcc_rd(GDSC_MVSC, &v) || !(v & GDSC_PWR_ON) || !vcc_rd(GDSC_MVS0, &v) || !(v & GDSC_PWR_ON)) {
		return false;
	}
	for (unsigned i = 0; i < BRANCHES; i++) {
		if (!vcc_rd(branches[i].offset, &v) || (v & CLK_OFF)) {
			return false;
		}
	}
	return true;
}

static const char *
clock_state(uint32_t cbcr)
{
	return (cbcr & CLK_OFF) ? "off" : "on";
}

/* ---- step 1: what is there, read only ---- */

static void
step_probe(void)
{
	static const struct { const char *name; uint32_t offset; } gccs[] = {
		{ "gcc_video_ahb", GCC_VIDEO_AHB }, { "gcc_video_axi", GCC_VIDEO_AXI }, { "gcc_video_xo", GCC_VIDEO_XO },
	};
	uint32_t smrs, matched = 0, valid = 0;

	for (unsigned i = 0; i < 3; i++) {
		uint32_t v = rd(gcc + gccs[i].offset);

		say("venus: %s %#010x: %s, enable %u, hw_ctl %u\n", gccs[i].name, v, clock_state(v), v & 1, (v >> 1) & 1);
	}
	say("venus: mnoc_sf_0_tbu vote %#010x (power %s); efuse %#010x (multipipe %s)\n", rd(gcc + GCC_TBU_SF_VOTE),
	    (rd(gcc + GCC_TBU_SF_VOTE) >> 31) ? "on" : "OFF", rd(efuse), (rd(efuse) & EFUSE_NO_MPIPE) ? "disabled" : "allowed");
	smrs = rd(smmu + 0x20) & 0xff;
	for (uint32_t i = 0; i < smrs && i < 128; i++) {
		uint32_t smr = rd(smmu + SMMU_SMR(i)), id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;

		if (!(smr >> 31)) {
			continue;
		}
		valid++;
		for (uint32_t sid = 0x1080; sid <= 0x10ff; sid++) {
			if (((id ^ sid) & ~mask & 0x7fff) == 0) {
				uint32_t s2cr = rd(smmu + SMMU_S2CR(i));

				say("venus: SMMU SMR%u %#010x matches the video SID %#x: S2CR %#010x (type %u, bank %u)\n", i, smr, sid,
				    s2cr, (s2cr >> 16) & 3, s2cr & 0xff);
				matched++;
				break;
			}
		}
	}
	say("venus: SMMU: %u stream matches, %u valid, %u for the video SIDs\n", smrs, valid, matched);
	if (!ahb_on()) {
		say("venus: the video clock controller not read: its AHB clock is off\n");
		return;
	}
	{
		uint32_t mode = 0, l = 0, op = 0, rcg = 0, cfg = 0, v = 0;

		(void)vcc_rd(PLL_MODE, &mode);
		(void)vcc_rd(PLL_L, &l);
		(void)vcc_rd(PLL_OPMODE, &op);
		(void)vcc_rd(IRIS_RCG, &rcg);
		(void)vcc_rd(IRIS_CFG, &cfg);
		say("venus: PLL0 mode %#010x (lock %u, out %u, fsm %u), L %#x, opmode %u; iris clock cmd %#010x cfg %#010x "
		    "(source %u, divider field %u)\n", mode, mode >> 31, mode & 1, (mode >> 20) & 1, l & 0xffff, op, rcg, cfg,
		    (cfg >> 8) & 7, cfg & 0x1f);
		(void)vcc_rd(GDSC_MVSC, &v);
		say("venus: GDSC mvsc %#010x", v);
		(void)vcc_rd(GDSC_MVS0, &v);
		say(", mvs0 %#010x", v);
		(void)vcc_rd(GDSC_MVS1, &v);
		say(", mvs1 %#010x\n", v);
		for (unsigned i = 0; i < BRANCHES; i++) {
			(void)vcc_rd(branches[i].offset, &v);
			say("venus: clock %s %#010x: %s\n", branches[i].name, v, clock_state(v));
		}
		(void)vcc_rd(VIDEO_CC_XO, &v);
		say("venus: clock xo %#010x: %s\n", v, clock_state(v));
	}
}

/* ---- step 2: power ---- */

static bool
gcc_clock_on(uint32_t offset, const char *name, bool quiet)
{
	if (!(rd(gcc + offset) & CBCR_EN)) {
		wr(gcc + offset, rd(gcc + offset) | CBCR_EN);
	}
	for (int i = 0; i < 100; i++) {
		if (!(rd(gcc + offset) & CLK_OFF)) {
			say("venus: %s on (%#010x)\n", name, rd(gcc + offset));
			return true;
		}
		sleep_ms(1);
	}
	if (!quiet) {
		say("venus: %s still off after 100 ms (%#010x)\n", name, rd(gcc + offset));
	}
	return false;
}

static bool
branch_on(const struct branch *b)
{
	uint32_t v;

	if (!vcc_rd(b->offset, &v) || (!(v & CBCR_EN) && !vcc_update(b->offset, CBCR_EN, CBCR_EN))) {
		return false;
	}
	if (!vcc_wait(b->offset, CLK_OFF, 0, 100)) {
		(void)vcc_rd(b->offset, &v);
		say("venus: STOP: clock %s still off after 100 ms (%#010x)\n", b->name, v);
		return false;
	}
	return true;
}

static void
branch_off(const struct branch *b)
{
	uint32_t v;

	if (!vcc_rd(b->offset, &v) || !(v & CBCR_EN)) {
		return;
	}
	(void)vcc_update(b->offset, CBCR_EN, 0);
	if (b->voted) {
		delay(10);
	} else if (!vcc_wait(b->offset, CLK_OFF, CLK_OFF, 100)) {
		say("venus: clock %s did not stop in 100 ms, going on\n", b->name);
	}
}

static bool
gdsc_on(uint32_t offset, const char *name)
{
	uint32_t v;

	if (!vcc_rd(offset, &v)) {
		return false;
	}
	if (v & GDSC_HW_CONTROL) {      /* in hardware mode the domain may collapse under us: software mode, as downstream */
		(void)vcc_update(offset, GDSC_HW_CONTROL, 0);
		if (!vcc_rd(offset, &v) || (v & GDSC_HW_CONTROL)) {
			say("venus: STOP: GDSC %s stays in hardware control (%#010x)\n", name, v);
			return false;
		}
	}
	if (!(v & GDSC_PWR_ON) || (v & GDSC_SW_COLLAPSE)) {
		(void)vcc_update(offset, GDSC_SW_COLLAPSE, 0);
	}
	if (!vcc_wait(offset, GDSC_PWR_ON, GDSC_PWR_ON, 100)) {
		(void)vcc_rd(offset, &v);
		say("venus: STOP: GDSC %s not on after 100 ms (%#010x)\n", name, v);
		return false;
	}
	(void)vcc_rd(offset, &v);
	say("venus: GDSC %s on (%#010x)\n", name, v);
	return true;
}

static void
gdsc_off(uint32_t offset, const char *name)
{
	uint32_t v;

	if (!vcc_rd(offset, &v) || ((v & GDSC_SW_COLLAPSE) && !(v & GDSC_PWR_ON))) {
		return;
	}
	(void)vcc_update(offset, GDSC_SW_COLLAPSE, GDSC_SW_COLLAPSE);
	if (!vcc_wait(offset, GDSC_PWR_ON, 0, 100)) {
		say("venus: GDSC %s still on after 100 ms, going on\n", name);
	}
}

/* clk_fabia_pll_configure + alpha_pll_fabia_enable with video_pll0_config (videocc-sdmmagpie.c) */
static bool
pll_on(uint32_t l)
{
	uint32_t mode = 0, op = 0, now = 0;

	if (!vcc_rd(PLL_MODE, &mode) || !vcc_rd(PLL_OPMODE, &op) || !vcc_rd(PLL_L, &now)) {
		return false;
	}
	if (mode & PLL_VOTE_FSM) {
		say("venus: STOP: PLL0 is in vote mode (%#010x)\n", mode);
		return false;
	}
	if ((op & PLL_RUN) && (mode & PLL_OUTCTRL)) {
		if ((now & 0xffff) == l) {
			say("venus: PLL0 runs already at L %#x\n", l);
			return true;
		}
		say("venus: STOP: PLL0 runs at L %#x, not %#x\n", now & 0xffff, l);
		return false;
	}
	if (mode & ~(PLL_RESET_N | PLL_UPDATE_BYPASS | PLL_LOCK)) {
		say("venus: STOP: PLL0 neither in reset nor in standby (mode %#010x)\n", mode);
		return false;
	}
	wr(vcc + PLL_L, l);
	wr(vcc + PLL_CONFIG, 0x20485699);
	wr(vcc + PLL_CONFIG_U, 0x00002067);
	wr(vcc + PLL_USER, 0x00000001);
	wr(vcc + PLL_USER_U, 0x00004805);
	wr(vcc + PLL_TEST_U, 0x40000000);
	(void)vcc_update(PLL_MODE, PLL_UPDATE_BYPASS, PLL_UPDATE_BYPASS);
	(void)vcc_update(PLL_MODE, PLL_RESET_N, PLL_RESET_N);
	(void)vcc_update(PLL_MODE, PLL_OUTCTRL, 0);
	wr(vcc + PLL_OPMODE, 0);
	(void)vcc_update(PLL_MODE, PLL_RESET_N, PLL_RESET_N);
	wr(vcc + PLL_OPMODE, PLL_RUN);
	if (!vcc_wait(PLL_MODE, PLL_LOCK, PLL_LOCK, 100)) {
		(void)vcc_rd(PLL_MODE, &mode);
		say("venus: STOP: PLL0 did not lock in 100 ms (mode %#010x): back to standby\n", mode);
		wr(vcc + PLL_OPMODE, 0);
		return false;
	}
	(void)vcc_update(PLL_USER, PLL_OUTPUTS, PLL_OUTPUTS);
	(void)vcc_update(PLL_MODE, PLL_OUTCTRL, PLL_OUTCTRL);
	(void)vcc_rd(PLL_MODE, &mode);
	say("venus: PLL0 locked, L %#x (%u MHz; mode %#010x)\n", l, l * 192 / 10, mode);
	return true;
}

static void
pll_off(void)
{
	uint32_t mode = 0, op = 0;

	if (!vcc_rd(PLL_MODE, &mode) || !vcc_rd(PLL_OPMODE, &op) || (mode & PLL_VOTE_FSM) ||
	    (!(mode & PLL_OUTCTRL) && !(op & PLL_RUN))) {
		return;
	}
	(void)vcc_update(PLL_MODE, PLL_OUTCTRL, 0);
	(void)vcc_update(PLL_USER, PLL_OUTPUTS, 0);
	wr(vcc + PLL_OPMODE, 0);
}

/* the iris clock's source and divider (clk_rcg2_configure, no M/N) */
static bool
iris_clock(uint32_t source, uint32_t divider_field)
{
	uint32_t cfg = 0, cmd = 0;

	if (!vcc_rd(IRIS_CFG, &cfg)) {
		return false;
	}
	cfg &= ~((7u << 8) | 0x1fu | (3u << 12) | (1u << 20));
	wr(vcc + IRIS_CFG, cfg | source << 8 | divider_field);
	(void)vcc_update(IRIS_RCG, 1, 1);
	if (!vcc_wait(IRIS_RCG, 1, 0, 100)) {
		(void)vcc_rd(IRIS_RCG, &cmd);
		say("venus: STOP: the iris clock did not take its new source (cmd %#010x)\n", cmd);
		return false;
	}
	return true;
}

static void
power_off(void)
{
	uint32_t cfg = 0;

	if (ahb_on()) {
		for (unsigned i = BRANCHES; i-- > 0;) {
			branch_off(&branches[i]);
		}
		gdsc_off(GDSC_MVS0, "mvs0");
		gdsc_off(GDSC_MVSC, "mvsc");
		if (vcc_rd(IRIS_CFG, &cfg) && ((cfg >> 8) & 7) == 1) {
			(void)iris_clock(0, 1);         /* off the PLL before it stops (downstream enable_safe_config) */
		}
		pll_off();
	}
	if (rd(gcc + GCC_VIDEO_AXI) & CBCR_EN) {
		wr(gcc + GCC_VIDEO_AXI, rd(gcc + GCC_VIDEO_AXI) & ~CBCR_EN);
	}
	if (ahb_hw_ctl_was) {   /* gcc_video_ahb itself stays enabled (critical in mainline): only its hardware control back */
		wr(gcc + GCC_VIDEO_AHB, rd(gcc + GCC_VIDEO_AHB) | GCC_HW_CTL);
		ahb_hw_ctl_was = false;
	}
	(void)hakios_rpmh_bcm_votes(bcms, 2, 0);
	say("venus: powered off (gcc_video_ahb %#010x, gcc_video_axi %#010x)\n", rd(gcc + GCC_VIDEO_AHB), rd(gcc + GCC_VIDEO_AXI));
}

static bool
power_on(void)
{
	uint32_t l = (rd(efuse) & EFUSE_NO_MPIPE) ? 0x14 : 0x19;
	bool axi;

	if (hakios_rpmh_bcm_votes(bcms, 2, BCM_ON_VOTE) != 0) {
		say("venus: STOP: no MM2/MM3 bandwidth\n");
		return false;
	}
	if (rd(gcc + GCC_VIDEO_AHB) & GCC_HW_CTL) {     /* so that CLK_OFF says what the clock does */
		ahb_hw_ctl_was = true;
		wr(gcc + GCC_VIDEO_AHB, (rd(gcc + GCC_VIDEO_AHB) & ~GCC_HW_CTL) | CBCR_EN);
	}
	if (!gcc_clock_on(GCC_VIDEO_AHB, "gcc_video_ahb", false)) {
		power_off();
		return false;
	}
	axi = gcc_clock_on(GCC_VIDEO_AXI, "gcc_video_axi", true);       /* may only show on once the GDSCs are */
	if (!pll_on(l) || !iris_clock(1, 3) || !gdsc_on(GDSC_MVSC, "mvsc") || !gdsc_on(GDSC_MVS0, "mvs0") ||
	    (!axi && !gcc_clock_on(GCC_VIDEO_AXI, "gcc_video_axi", false))) {
		power_off();
		return false;
	}
	for (unsigned i = 0; i < BRANCHES; i++) {
		if (!branch_on(&branches[i])) {
			power_off();
			return false;
		}
	}
	if (!core_ok()) {
		say("venus: STOP: a clock or GDSC went off before the core was read\n");
		power_off();
		return false;
	}
	say("venus: POWERED: the wrapper's HW version %#010x\n", rd(core + WRAP_HW_VERSION));
	return true;
}

/* ---- the run ---- */

static void
venus_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t steps = 0, wait_s = 60;

	PE_parse_boot_argn("venus", &steps, sizeof(steps));
	PE_parse_boot_argn("venus_delay", &wait_s, sizeof(wait_s));
	sleep_ms(wait_s * 1000);
	gcc = ml_io_map(GCC_BASE, GCC_SIZE);
	vcc = ml_io_map(VCC_BASE, VCC_SIZE);
	core = ml_io_map(CORE_BASE, CORE_SIZE);
	efuse = ml_io_map(trunc_page(EFUSE_VIDEO), PAGE_SIZE) + (EFUSE_VIDEO & PAGE_MASK);
	smmu = ml_io_map(SMMU_BASE, PAGE_SIZE);
	if (!gcc || !vcc || !core || !efuse || !smmu) {
		say("venus: the registers could not be mapped\n");
		thread_terminate(current_thread());
		return;
	}
	say("venus: the video engine, steps 1 to %u\n", steps);
	step_probe();
	if (steps >= 2 && power_on()) {
		power_off();
		say("venus: step 2 done: powered on and off\n");
	}
	say("venus: done\n");
	thread_terminate(current_thread());
}

static thread_call_t venus_call;

static void
venus_go(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	thread_t thread;
	uint32_t steps = 0;

	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990)) {
		return;         /* the Pixel 4a (the SM7150 board) only */
	}
	if (PE_parse_boot_argn("venus", &steps, sizeof(steps)) && steps != 0 &&
	    kernel_thread_start(venus_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

__startup_func
static void
hakios_venus_sm7150_init(void)
{
	uint64_t deadline;

	venus_call = thread_call_allocate(venus_go, NULL);
	clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(venus_call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_venus_sm7150_init);
