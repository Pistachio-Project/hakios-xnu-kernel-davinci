/*
 * The GPU: an Adreno of the A660 family (642, 642L, 643), woken step by step up to a picture that
 * it fills and the panel shows. Where its blocks are is the SoC file's adreno { }, what differs
 * from one GPU to the next the board's gpu { }; nothing here is touched unless a boot-arg asks for it.
 *
 * Boot-arg gpu=1, on the phone and with the GPU's firmware in the small image: the GPU is
 * started while the system starts and kept for the window server to draw with (the service
 * HakiosGPU; "the GPU kept on" below). Should a step fail, one line says which, and the system
 * draws in software as it does without the boot-arg.
 *
 * The steps are how this was found out, and they stay for looking: how much of the GPU a kernel
 * under Qualcomm's hypervisor may reach was not known, and an access the hypervisor does not
 * like ends the run, at once or a quarter of a minute later, and often without a word. adreno=N
 * performs steps 1 to N and stops; a step says what it is about to touch before it touches it
 * and what it found after, reads come before writes, and a step that does not find what it
 * needs ends the sequence instead of going on blind.
 *
 *   1  reads   what feeds the GPU from outside: its clocks in the global clock controller, and
 *              the names RPMh knows its supplies by
 *   2  reads   the fuses that say which GPU this is
 *   3  reads   the GPU's own clock controller, as the boot loader left it
 *   4  writes  the "CX" power switch on: the half of the GPU block that is not the 3D core --
 *              the power management processor ("GMU"), the bus interface, the GPU's SMMU
 *   5  writes  the clocks of that half on, and measures with the SoC's frequency counter whether
 *              they run: the control register of one of them does not say
 *   6  reads   the first words from the GPU block itself: registers of the GMU (among them a
 *              counter that should be seen counting) and of the bus interface
 *   7  reads   the GMU's own channel to RPMh
 *   8  reads   the SMMU in front of the GPU: its ID registers, and which stream goes where
 *   9  reads   that SMMU's first translation context
 *  10  writes  two words into the GMU's memory and reads them back: the way its firmware goes
 *  11  asks    TrustZone questions that pass no memory: whether it takes calls from this kernel,
 *              and which firmware images it says it authenticates
 *  12  asks    TrustZone to check the signature of the GPU's "zap shader", the signed image
 *              without which the 3D core stays locked in secure mode: its header goes from the
 *              small image (fw/a660_zap.mdt) into memory of ours that TrustZone is pointed at
 *  13  writes  page tables for the memory the GMU's firmware asks for, and the SMMU: a
 *              translation context with those tables, and the GMU's requests sent through it
 *  14  writes  the GMU's firmware (fw/a660_gmu.bin) into its own memory and into that memory
 *  15  writes  the GMU's configuration, and lets its processor out of reset: the firmware runs
 *  16  writes  the GMU's connection to RPMh; starts its message queues ("HFI")
 *  17  talks   to the GMU: the tables it needs, and the request to power the 3D core, whose
 *              registers are then read
 *  18  writes  the 3D core's translation context, with its ring and its microcode
 *              (fw/a660_sqe.fw) in it
 *  19  asks    TrustZone to load the zap shader (and first to give up the one a kernel before
 *              this one may have left; the stop at the end of a run asks for that too)
 *  20  writes  the 3D core's registers; starts its command processor and gives it its first
 *              command
 *  21  commands the 3D core out of secure mode, and to write a word into a page of ours
 *  22  commands a picture filled with three colours, and shows it on the panel
 * When the steps are over, what they started is stopped again, in reverse, and the CX half
 * switched off: nothing of the GPU block outlives the run (its SMMU contexts point into this
 * kernel's memory), and the next one starts from what the phone's own start leaves.
 *
 * The firmware is the phone's own, from /vendor/firmware of its Android. There is no register that holds the chip ID (0x06030500,
 * "qcom,chipid" in the device tree): the fuses of step 2 are all the hardware says about
 * itself, and the GMU's version is a property of its firmware.
 *
 * More boot-args:
 *   adreno_only=K      step K alone (what steps 6 to 10 need, they check for themselves: within
 *                      one session of the loader, power and clocks stay as an earlier run left them)
 *   adreno_skip=MASK   leave out the steps whose bits are set (bit 2 = step 2)
 *   adreno_pause=MS    how long the newest step waits after announcing a group of accesses
 *                      (default 2200). The loader, watching from another core (bootcpu=N), writes
 *                      the end of our log to storage every two seconds, and after a silent reset
 *                      that note is all there is.
 *   adreno_fine=1      the newest step waits like that before every single access
 *   adreno_keep=1      with adreno=21: the GPU is not stopped again but kept for the system to draw
 *                      with, through the service HakiosGPU (see "the GPU kept on" below); it is
 *                      given back when the run ends (adreno_dirty=1: left as a panic leaves it)
 *   adreno_speed=N     step 17 asks the GMU for the 3D core's Nth speed: 1 315 MHz, 2 450 MHz,
 *                      3 550 MHz (the default: the most this phone's GPU is rated for)
 *   adreno_blind=1     step 20 starts the command processor with its microcode nowhere, and
 *   adreno_stream1=N   step 18 leaves the core's second stream out (0) or gives it an empty
 *                      context of its own (2): what the SMMU then records shows what the core
 *                      asks for. With 0 and the microcode in place the phone resets.
 *   adreno_watch=S     after the last step, say once a second for S seconds (default 20) that
 *                      the machine is still alive, and what was written last
 *   adreno_return=1    when all is over, go back to the loader instead of starting the system
 *   display_probe=1    before any step: read what the firmware left the display controller
 *                      doing (display_probe() below; two clocks are turned on, nothing else written)
 *   display_probe=2    that, and first every source pipe, control, mixer, ping-pong and interface of the display
 *                      block, and the SMMU's match for its stream (dpu_pipeline() below: how the firmware built the
 *                      scan-out; nothing more is written)
 * The system does not go on starting until all of this is over, so that the end of the log is
 * ours; the touch screen driver's start would talk across it (leave touchscreen=1 out).
 *
 * Addresses are from the phone's own device tree ("dt:" below; the nodes qcom,kgsl-3d0@3d00000,
 * qcom,gmu@3d69000, clock-controller@3d90000, qcom,gdsc@3d9106c, kgsl-smmu@3da0000,
 * qfprom@780000), register layouts from Linux, where SC7280 is this SoC: drivers/clk/qcom/
 * {gcc,gpucc}-sc7280.c, gdsc.c, clk-rcg2.c, drivers/gpu/drm/msm/adreno/a6xx_gmu.c with
 * registers/adreno/a6xx{,_gmu}.xml, drivers/iommu/arm/arm-smmu/arm-smmu.h, drivers/soc/qcom/
 * cmd-db.c, drivers/firmware/qcom/qcom_scm{,-smc}.c, drivers/soc/qcom/mdt_loader.c. The phone's
 * vendor kernel agrees on every offset used here, and is the only source for the frequency counter.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "scm.h"
#include "smmu.h"
#include "cache.h"
#include "adreno_profile.h"

#include "board.h"

/*
 * The Pixel 4a's Adreno 618 (feature gpu-a618) has a driver of its own, bsd/dev/board/adreno_a618.c, from the Darwin 16.5
 * port of that phone: on such a board each entry point of this file hands over to it.
 */
void a618_adreno_quiesce(void);
void a618_gpu_stop(void);
void a618_adreno_stop(void);
bool a618_gpu_ready(void);
bool a618_gpu_parameter(uint32_t which, uint64_t *value);
uint64_t a618_gpu_address(uint64_t size);
void a618_gpu_address_free(uint64_t address, uint64_t size);
void a618_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost,
    uint32_t *refused);
bool a618_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void a618_gpu_mapped(void);
bool a618_gpu_unmap(uint64_t address, uint64_t size);
void a618_gpu_to_memory(void *start, uint64_t size);
bool a618_gpu_done(uint32_t fence);
bool a618_gpu_irq_on(void);
void a618_gpu_noticed(uint32_t fence);
uint32_t a618_gpu_last(void);
void a618_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7]);
uint64_t a618_gpu_ring_wait(void);
uint32_t a618_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
void a618_gpu_fence_times(uint32_t fence, uint64_t out[8]);
void a618_gpu_watchdog(void);
void a618_gpu_sample(uint64_t out[8]);
void a618_gpu_note_enter(uint64_t enter_ns, uint64_t locked_ns, uint32_t pid);
void a618_gpu_report(const char *why);
bool a618_gpu_recover(void);
void a618_adreno_minute(void);
bool a618_gpu_cap_range(uint32_t *lowest, uint32_t *top);
uint32_t a618_gpu_cap_mhz(void);
bool a618_gpu_set_cap(uint32_t max_level);
void a618_adreno_init(void);

static inline bool
gpu_is_a618(void)
{
	return hakios_board_has(HAKIOS_HAS_GPU_A618);
}
#include "log.h"
#include "time.h"

static const struct adreno_board_profile *gpu_profile;

static uint32_t last_step, skip_steps, pause_ms = 2200, fine, watch_seconds = 20;
static uint32_t step;                   /* the one being performed */
static uint32_t speed_bin;              /* which of the GPUs of this kind the fuses say this is (step 2) */
static uint32_t newest_step;            /* the highest one asked for: the one that has not been seen to work */
static char last_write[96] = "nothing written";
static bool quiet;                      /* repeating accesses that have been announced and seen to work: say nothing */

/*
 * The kernel's log reaches the loader when a run is over, and a run that ends in a reset
 * without a word leaves none. The loader also reads a log of the kernel's from another core
 * while it runs (loader_return.c; bench keeps it with BENCH_FOLLOW): every line said here goes there
 * as well, before the next register is touched.
 */

HAKIOS_DEFINE_SAY(true)
#define printf say

/* ---- register access ------------------------------------------------------------------------------- */

/* One access is one plain load or store of a general register: board/mmio.h says why. */
#define HAKIOS_MMIO_EXACT
#include "mmio.h"

#if defined(HAKIOS_MMIO_TEST)
/* (a test's model of the registers answers by words: a byte is taken out of the word it lies in) */
static uint32_t
rd8(vm_offset_t address)
{
	return hakios_test_rd(address & ~(vm_offset_t)3) >> 8 * (address & 3) & 0xff;
}
#else
static uint32_t __attribute__((noinline))
rd8(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldrb %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}
#endif

/* A stretch of registers; mapped when a step first needs it. */
struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		printf("adreno: %s is at %#x\n", b->name, b->phys);
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(bool single_access)
{
	if (step == newest_step && pause_ms && (!single_access || fine)) {
		sleep_ms(pause_ms);
	}
}

/* What a step is about to do, in a line. */
static void
announce(const char *what)
{
	printf("adreno: step %u: %s\n", step, what);
	hold(false);
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (quiet) {
		return rd(b->base + offset);
	}
	if (step == newest_step) {
		printf("adreno: %u: about to read %s %s at %#x\n", step, b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd(b->base + offset);
	printf("adreno: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	if (!quiet) {
		printf("adreno: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
		snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name,
		    b->phys + offset);
		hold(true);
	}
	wr(b->base + offset, value);
}

/* Set bits of a register unless they are set. Returns what the register holds afterwards. */
static uint32_t
set(struct block *b, const char *name, uint32_t offset, uint32_t bits)
{
	uint32_t was = get(b, name, offset);

	if ((was & bits) == bits) {
		return was;
	}
	put(b, name, offset, was | bits);
	return get(b, name, offset);
}

/* Look at a register that has been read before until the masked bits have the value, for so many milliseconds. */
static bool
wait_for(struct block *b, uint32_t offset, uint32_t mask, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if ((rd(b->base + offset) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	return (rd(b->base + offset) & mask) == value;
}

/* ---- step 1: the clocks from outside, and RPMh's names ------------------------------------------------ */

/*
 * dt: clock-controller@100000 (qcom,yupik-gcc). The GPU's clocks there, by the names the GPU's
 * nodes give them: gcc_gpu_memnoc_gfx and gcc_gpu_snoc_dvm_gfx (its two bus connections),
 * "axi_clk" = gcc_ddrss_gpu_axi (memory), gcc_gpu_cfg_ahb (the registers of its clock controller);
 * and the two taps of the 600 MHz PLL that its clock controller takes as inputs. None of them is
 * among that node's protected-clocks, the ones the hypervisor keeps to itself. Offsets:
 * gcc-sc7280.c. The touch screen driver uses this controller too.
 */
static struct block gcc = { "gcc", 0, 0x80000 };                        /* soc: clocks { } gcc */
#define GCC_PLL_VOTE            0x52000         /* bit 15: gcc_gpu_gpll0_clk_src (600 MHz), bit 16: ..._div_clk_src (300 MHz) */
#define GCC_PLL_VOTE_GPU_DIV    (1u << 16)
#define GCC_GPU_CFG_AHB_CBCR    0x71004
#define GCC_GPU_MEMNOC_GFX_CBCR 0x7100c
#define GCC_GPU_SNOC_DVM_GFX_CBCR 0x71018
#define GCC_DDRSS_GPU_AXI_CBCR  0x71154
#define CBCR_ENABLE             (1u << 0)       /* a clock's control register: on */
#define CBCR_OFF                (1u << 31)      /* ... and whether it is in fact off */

/* dt: the reserved memory "qcom,cmd-db": the boot loader's list of what RPMh can switch (cmd-db.c);
 * where it is and how long, the SoC file's rpmh { } */
#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)

#include "cmd_db.h"

static const struct cmd_db_header *cmd_db;

/*
 * Where RPMh has a resource (0: nowhere) and, for a supply rail, the levels it knows: the GMU's
 * firmware is told the levels by their position in this list.
 */
static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count)
{
	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);       /* memory, not registers */
	}
	return hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, 16, level_count);
}

static void
show_rpmh_resource(const char *name)
{
	uint16_t level[16];
	unsigned count = 0;
	uint32_t address = rpmh_resource(name, level, &count);
	char levels[160];
	int at = 0;

	if (address == 0) {
		printf("adreno: %u: RPMh has no \"%s\"\n", step, name);
		return;
	}
	levels[0] = 0;
	for (unsigned l = 0; l < count && at < (int)sizeof(levels) - 8; l++) {
		at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", level[l]);
	}
	printf("adreno: %u: RPMh has \"%s\" at %#x; levels:%s\n", step, name, address, levels);
}

static bool
step_outside(void)
{
	announce("read the GPU's clocks in the global clock controller (registers the touch screen driver uses too)");
	get(&gcc, "pll votes", GCC_PLL_VOTE);
	get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	get(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR);
	get(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR);
	get(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR);

	announce("look up the GPU's supply rails in the boot loader's list of RPMh resources (the command database)");
	show_rpmh_resource("gfx.lvl");          /* the 3D core's own rail (dt: VDD_GFX_LEVEL, PM8350C S7) */
	show_rpmh_resource("cx.lvl");           /* the rail of the CX half, shared with most of the SoC */
	show_rpmh_resource("mx.lvl");           /* memories */
	return true;
}

/* ---- step 2: the fuses ------------------------------------------------------------------------------- */

/*
 * dt: qfprom@780000 with gpu_speed_bin@1e9 (two bytes, 8 bits from bit 5) and gpu_gaming_bin@1f5
 * (bit 5). Linux has the same cell 0x4000 further on, in the error-corrected copy of the fuses
 * (sc7280.dtsi: efuse@784000), and that is the copy it reads under this hypervisor on sibling
 * boards; so that one first.
 */
static struct block qfprom = { "qfprom", 0, 0x7000 };                   /* soc: adreno { } qfprom */
#define QFPROM_CORRECTED        0x4000
#define QFPROM_GPU_SPEED_BIN    (gpu_profile ? gpu_profile->speed_fuse : 0x1e9)
#define QFPROM_GPU_GAMING_BIN   (gpu_profile ? gpu_profile->gaming_fuse : 0x1f5)

static uint32_t
get8(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (step == newest_step) {
		printf("adreno: %u: about to read %s %s at %#x (a byte)\n", step, b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd8(b->base + offset);
	printf("adreno: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static bool
step_fuses(void)
{
	uint32_t bin, gaming;

	announce("read the GPU's fuses in the error-corrected copy (0x784000), which Linux reads");
	bin = get8(&qfprom, "speed bin, low", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN);
	bin |= get8(&qfprom, "speed bin, high", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN + 1) << 8;
	bin = bin >> 5 & 0xff;
	speed_bin = bin;
	gaming = get8(&qfprom, "gaming bin", QFPROM_CORRECTED + QFPROM_GPU_GAMING_BIN) >> 5 & 1;
	/* dt: qcom,gpu-models: some speed bins are sold under another name (gpu { } alt-model, alt-bins: on the first phone 0xac and 0xbe as the 643) */
	printf("adreno: %u: speed bin %u: %s; gaming bin %u\n", step, bin,
	    gpu_profile == NULL ? "unknown" :
	    gpu_profile->alt_model != NULL && (bin == gpu_profile->alt_bins[0] || bin == gpu_profile->alt_bins[1]) ?
	    gpu_profile->alt_model : gpu_profile->model,
	    gaming);

	announce("read the same fuses where the phone's device tree has them (0x780000)");
	bin = get8(&qfprom, "raw speed bin, low", QFPROM_GPU_SPEED_BIN);
	bin |= get8(&qfprom, "raw speed bin, high", QFPROM_GPU_SPEED_BIN + 1) << 8;
	printf("adreno: %u: raw speed bin %u\n", step, bin >> 5 & 0xff);
	return true;
}

/* ---- step 3: the GPU's clock controller ----------------------------------------------------------------- */

/*
 * dt: clock-controller@3d90000 (qcom,yupik-gpucc), 0x9000 long; offsets: gpucc-sc7280.c. Its
 * registers answer only while gcc_gpu_cfg_ahb runs, which Linux turns on for good when it
 * starts (gcc-sc7280.c, the end of the probe function).
 */
static struct block gpucc = { "gpucc", 0, 0x9000 };                     /* soc: adreno { } gpucc */
#define GPUCC_PLL0_MODE         0x0000          /* the 3D core's PLL: bit 31 locked, bit 0 output on; +4: times 19.2 MHz */
#define GPUCC_PLL1_MODE         0x0100          /* a 500 MHz PLL, an alternative source for the GMU's clock */
#define GPUCC_CXO_AON_CBCR      0x1004
#define GPUCC_GX_SW_RESET       0x1008          /* dt: gpu_gx_sw_reset */
#define GPUCC_GX_GDSCR          0x100c          /* dt: gpu_gx_gdsc, the 3D core's power switch: the GMU's to operate */
#define GPUCC_GX_GMU_CBCR       0x1064
#define GPUCC_CX_GDSCR          0x106c          /* dt: gpu_cx_gdsc */
#define GPUCC_AHB_CBCR          0x1078          /* gpu_cc_ahb_clk: the register bus inside the GPU block */
#define GPUCC_CX_GMU_CBCR       0x1098          /* gpu_cc_cx_gmu_clk: the GMU */
#define GPUCC_CXO_CBCR          0x109c          /* gpu_cc_cxo_clk: the crystal, for the GMU's timers */
#define GPUCC_GMU_RCGR          0x1120          /* gpu_cc_gmu_clk_src: +0 command, +4 source and divider */
#define GPUCC_CB_CBCR           0x1170          /* gpu_cc_cb_clk: Linux keeps it on always */
#define GPUCC_HUB_AON_CBCR      0x1178          /* gpu_cc_hub_aon_clk */
#define GPUCC_HUB_RCGR          0x117c          /* gpu_cc_hub_clk_src */
#define GPUCC_HUB_CX_INT_CBCR   0x1204          /* gpu_cc_hub_cx_int_clk */
#define GPUCC_CX_HW_CTRL        0x1540          /* dt: gpu_cx_hw_ctrl: bit 31 is where the vendor's driver sees CX come on */
#define GPUCC_GX_DOMAIN_MISC    0x158c          /* dt: gpu_gx_domain_addr */
#define GPUCC_SMMU_VOTE_CBCR    0x5000          /* gpu_cc_hlos1_vote_gpu_smmu_clk: our vote for the SMMU's clock */

#define GDSC_SW_COLLAPSE        (1u << 0)       /* a power switch's control register (gdsc.c): off, by software */
#define GDSC_HW_CONTROL         (1u << 1)       /* something else than software operates it */
#define GDSC_POWER_ON           (1u << 31)

static bool
step_gpucc(void)
{
	announce("make sure the clock of the GPU clock controller's registers runs (gcc_gpu_cfg_ahb)");
	if ((set(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR, CBCR_ENABLE) & CBCR_OFF) &&
	    !wait_for(&gcc, GCC_GPU_CFG_AHB_CBCR, CBCR_OFF, 0, 10)) {
		printf("adreno: %u: it stays off (%#x): the GPU's clock controller would not answer\n", step,
		    rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}

	announce("read the GPU's clock controller as it is: the first access to the GPU's part of the SoC");
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET);
	get(&gpucc, "gx_domain_misc", GPUCC_GX_DOMAIN_MISC);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 multiplier", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&gpucc, "pll1 multiplier", GPUCC_PLL1_MODE + 4);
	get(&gpucc, "gmu_clk_src command", GPUCC_GMU_RCGR);
	get(&gpucc, "gmu_clk_src source", GPUCC_GMU_RCGR + 4);
	get(&gpucc, "hub_clk_src command", GPUCC_HUB_RCGR);
	get(&gpucc, "hub_clk_src source", GPUCC_HUB_RCGR + 4);
	get(&gpucc, "cxo_aon", GPUCC_CXO_AON_CBCR);
	get(&gpucc, "gx_gmu", GPUCC_GX_GMU_CBCR);
	get(&gpucc, "ahb", GPUCC_AHB_CBCR);
	get(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	get(&gpucc, "cxo", GPUCC_CXO_CBCR);
	get(&gpucc, "cb", GPUCC_CB_CBCR);
	get(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR);
	get(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	get(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR);
	return true;
}

/* ---- step 4: CX power --------------------------------------------------------------------------------- */

/* Not to touch the GPU's clock controller without the clock of its registers: where step 3 has not been. */
static bool
gpucc_answers(void)
{
	need(&gcc);
	need(&gpucc);
	if (rd(gcc.base + GCC_GPU_CFG_AHB_CBCR) & CBCR_OFF) {
		printf("adreno: %u: the GPU clock controller's registers have no clock (gcc gpu_cfg_ahb %#x): step 3\n", step,
		    rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}
	return true;
}

static bool
cx_is_on(void)
{
	return (rd(gpucc.base + GPUCC_CX_GDSCR) | rd(gpucc.base + GPUCC_CX_HW_CTRL)) & GDSC_POWER_ON;
}

static void stale_stop(void);
static bool cx_ours;                    /* step 4 switched CX on: gpu_block_stop() switches it off if a step failed */

/*
 * The switch hangs on the rail "cx.lvl", which is up for as long as the SoC runs at all; the
 * vendor's driver (gdsc-regulator.c) clears the collapse bit and waits for bit 31 of the register
 * the device tree calls hw-ctrl-addr, Linux for bit 31 of the control register itself.
 */
static bool
step_cx_power(void)
{
	uint32_t gdscr;

	if (!gpucc_answers()) {
		return false;
	}
	announce("switch the CX half of the GPU block on (gpu_cx_gdsc): clear the collapse bit of its power switch");
	gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (cx_is_on()) {
		/*
		 * A kernel that kept the GPU for the system to use (adreno_keep) leaves it running when
		 * its run ends. What it left -- the GMU's processor, the 3D core's power, the GMU's
		 * votes in RPMh, the SMMU's contexts pointing into memory that is somebody else's now --
		 * is taken down as gpu_block_stop() would have, and the start is from nothing.
		 */
		printf("adreno: %u: CX is on already: an earlier kernel left the GPU block running; stopping it first\n", step);
		stale_stop();
		if (cx_is_on()) {
			printf("adreno: %u: CX stays on: going on with it as it is\n", step);
			return true;
		}
		gdscr = rd(gpucc.base + GPUCC_CX_GDSCR);
	}
	if (gdscr & GDSC_HW_CONTROL) {
		printf("adreno: %u: the switch is under hardware control: not ours to operate\n", step);
		return false;
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	cx_ours = true;
	for (int i = 0; i < 500 && !cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (!cx_is_on()) {
		printf("adreno: %u: CX does not come on\n", step);
		return false;
	}
	printf("adreno: %u: CX is on\n", step);
	if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
		/*
		 * The 3D core kept its power while the rest of the block lost it: an ending that went
		 * wrong (a GMU that did not answer, before gpu_block_stop() switched the core off
		 * itself). Such a core is where it was, in the middle of things, and does not take the
		 * steps' commands (seen: step 21); switching it off from here has hung the whole phone
		 * (seen once). Left alone: no GPU until the phone has been restarted.
		 */
		printf("adreno: %u: THE 3D CORE HAS POWER ALREADY, left on by an earlier kernel: not usable until the phone is "
		    "restarted\n", step);
		return false;
	}
	return true;
}

/* ---- step 5: clocks ------------------------------------------------------------------------------------ */

#define RCG_UPDATE              (1u << 0)       /* command register (clk-rcg2.c): take the new source and divider */
#define RCG_SOURCE_MASK         0x371fu         /* [4:0] 2*divider-1, [10:8] source, [13:12] mode */
#define RCG_GPLL0_DIV(twice)    (6u << 8 | ((twice) - 1))       /* source 6: the 300 MHz tap; twice the divider wanted */

/* Turn a clock on and see it run. Not every clock's status can be believed (halt_check in Linux): `must` says which. */
static bool
clock_on(struct block *b, const char *name, uint32_t cbcr, bool must)
{
	if (!(set(b, name, cbcr, CBCR_ENABLE) & CBCR_OFF) || wait_for(b, cbcr, CBCR_OFF, 0, 10)) {
		return true;
	}
	printf("adreno: %u: %s %s stays off (%#x)%s\n", step, b->name, name, rd(b->base + cbcr),
	    must ? "" : "; its status bit is not one to rely on, going on");
	return !must;
}

static bool
clock_source(const char *name, uint32_t rcgr, uint32_t source)
{
	uint32_t was = get(&gpucc, name, rcgr + 4);

	if ((was & RCG_SOURCE_MASK) == source) {
		return true;
	}
	put(&gpucc, name, rcgr + 4, (was & ~RCG_SOURCE_MASK) | source);
	put(&gpucc, name, rcgr, rd(gpucc.base + rcgr) | RCG_UPDATE);
	if (!wait_for(&gpucc, rcgr, RCG_UPDATE, 0, 10)) {
		printf("adreno: %u: %s does not take its new source (command %#x)\n", step, name, rd(gpucc.base + rcgr));
		return false;
	}
	get(&gpucc, name, rcgr + 4);
	return true;
}

static bool measure_clocks(void);

/*
 * What of the global clock controller step 5 turned on itself (it was off when the phone started): given back by
 * gpu_block_stop() once CX is off, so the memory interconnect is not kept from its low power after the run.
 */
static struct {
	bool pll_vote, memnoc, snoc, ddrss;
} gcc_ours;

/*
 * The clocks the device tree gives the GMU and the SMMU, at the rates both the vendor's driver
 * and Linux bring the GMU up with: 200 MHz for the GMU, 150 MHz for the "hub" (a6xx_gmu_resume).
 * Both come from the 300 MHz tap of the global 600 MHz PLL, which runs anyway: no PLL of the
 * GPU's own has to be started.
 */
static bool
step_clocks(void)
{
	if (!gpucc_answers()) {
		return false;
	}
	if (!cx_is_on()) {
		printf("adreno: %u: CX is off: step 4\n", step);
		return false;
	}
	announce("in the global clock controller: ask for the 300 MHz tap for the GPU; the GPU's bus and memory clocks on");
	gcc_ours.pll_vote = gcc_ours.pll_vote || !(rd(gcc.base + GCC_PLL_VOTE) & GCC_PLL_VOTE_GPU_DIV);
	gcc_ours.memnoc = gcc_ours.memnoc || !(rd(gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.snoc = gcc_ours.snoc || !(rd(gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.ddrss = gcc_ours.ddrss || !(rd(gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & CBCR_ENABLE);
	set(&gcc, "pll votes", GCC_PLL_VOTE, GCC_PLL_VOTE_GPU_DIV);
	if (!clock_on(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, false) ||
	    !clock_on(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, true) ||
	    !clock_on(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, false)) {
		return false;
	}

	announce("in the GPU's clock controller: the GMU's clock to 200 MHz, the hub's to 150 MHz");
	if (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3)) ||       /* 300 MHz / 1.5 */
	    !clock_source("hub_clk_src", GPUCC_HUB_RCGR, RCG_GPLL0_DIV(4))) {       /* 300 MHz / 2 */
		return false;
	}

	announce("in the GPU's clock controller: the clocks of the GMU and of the SMMU on");
	if (!clock_on(&gpucc, "cb", GPUCC_CB_CBCR, false) ||
	    !clock_on(&gpucc, "cxo", GPUCC_CXO_CBCR, true) ||
	    !clock_on(&gpucc, "ahb", GPUCC_AHB_CBCR, false) ||
	    !clock_on(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR, true) ||
	    !clock_on(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR, true) ||
	    !clock_on(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||
	    !clock_on(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {
		return false;
	}
	return measure_clocks();
}

/*
 * Whether a clock runs is not always to be had from its control register: the one of the register
 * bus inside the GPU block, gpu_cc_ahb, reads 0 on this phone before and after its enable bit is
 * written (Linux, for which it has "no bit to check", writes the bit and waits 10 us). The SoC can
 * measure instead: a clock controller can put any of its clocks on a debug output, and the global
 * controller counts what it is given there against the crystal. The vendor's kernel shows the
 * result as "clk_measure"; registers, selections and procedure are its debugcc-yupik.c and
 * clk-debug.c (mainline Linux has no counterpart).
 */
#define GCC_DEBUG_MUX           0x62000         /* [9:0] which clock goes to the counter */
#define GCC_DEBUG_MUX_GPUCC     (gpu_profile ? gpu_profile->gcc_debug_gpucc : 0x146)
#define GCC_DEBUG_DIV           0x62004         /* [3:0] divider - 1; both controllers divide by 2 */
#define GCC_DEBUG_CBCR          0x62008
#define GCC_XO_DIV4_CBCR        0x6200c         /* the counter's time base: the crystal / 4, 4.8 MHz */
#define GCC_MEASURE_CTL         0x62038         /* [19:0] how many ticks of the time base to count for */
#define MEASURE_RUN             (1u << 20)
#define MEASURE_CLEAR           (1u << 21)
#define GCC_MEASURE_STATUS      0x6203c         /* [24:0] the count */
#define MEASURE_DONE            (1u << 25)
#define MEASURE_BRIEF           0x1000          /* ticks: a millisecond */
#define MEASURE_FULL            0x20000         /* 27 ms */
#define MEASURE_FAILED          0xffffffffu
#define GPUCC_DEBUG_DIV         0x10fc
#define GPUCC_DEBUG_CBCR        0x1100
#define GPUCC_DEBUG_MUX         0x1568          /* [7:0] which of the GPU's clocks */
#define GPUCC_DEBUG_CXO_AON     0x0b
#define GPUCC_DEBUG_GX_GFX3D    0x0d            /* the 3D core's own clock */
#define GPUCC_DEBUG_GX_GMU      0x11
#define GPUCC_DEBUG_AHB         0x12
#define GPUCC_DEBUG_CX_GMU      0x1a
#define GPUCC_DEBUG_CXO         0x1b
#define GPUCC_DEBUG_HUB_CX_INT  0x1c
#define GPUCC_DEBUG_CB          0x26
#define GPUCC_DEBUG_HUB_AON     0x27

/* Let the counter run for so many ticks of its time base; what it counted of the clock on its input. */
static uint32_t
count_clock(uint32_t ticks)
{
	uint32_t control = get(&gcc, "measure control", GCC_MEASURE_CTL) & ~(MEASURE_RUN | MEASURE_CLEAR | 0xfffffu);
	uint32_t status = 0;

	put(&gcc, "measure control", GCC_MEASURE_CTL, control | MEASURE_CLEAR);
	sleep_us(10);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks | MEASURE_RUN);
	for (int i = 0; i < 2000 && !(status & MEASURE_DONE); i++) {
		sleep_us(100);
		status = rd(gcc.base + GCC_MEASURE_STATUS);
	}
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	return status & MEASURE_DONE ? get(&gcc, "measure status", GCC_MEASURE_STATUS) & 0x1ffffff : MEASURE_FAILED;
}

/*
 * The rate in Hz of one of the GPU clock controller's clocks; 0 if it does not run, MEASURE_FAILED
 * if the counter does not finish. Everything that is changed for it is put back.
 */
static LCK_GRP_DECLARE(measure_lck_grp, "hakios-adreno-measure");
static LCK_MTX_DECLARE(measure_lock, &measure_lck_grp);   /* one user of the debug muxes at a time: bring-up, recovery, the thermal lines */

static uint32_t measure_locked(uint32_t select);

static uint32_t
measure(uint32_t select)
{
	uint32_t hz;

	lck_mtx_lock(&measure_lock);
	hz = measure_locked(select);
	lck_mtx_unlock(&measure_lock);
	return hz;
}

static uint32_t
measure_locked(uint32_t select)
{
	uint32_t gpu_mux = get(&gpucc, "debug mux", GPUCC_DEBUG_MUX), gpu_div = get(&gpucc, "debug divider", GPUCC_DEBUG_DIV);
	uint32_t gpu_cbcr = get(&gpucc, "debug output", GPUCC_DEBUG_CBCR), mux = get(&gcc, "debug mux", GCC_DEBUG_MUX);
	uint32_t div = get(&gcc, "debug divider", GCC_DEBUG_DIV), cbcr = get(&gcc, "debug input", GCC_DEBUG_CBCR);
	uint32_t base = get(&gcc, "crystal/4", GCC_XO_DIV4_CBCR), control = get(&gcc, "measure control", GCC_MEASURE_CTL);
	uint32_t brief, full;

	put(&gpucc, "debug mux", GPUCC_DEBUG_MUX, (gpu_mux & ~0xffu) | select);
	put(&gpucc, "debug divider", GPUCC_DEBUG_DIV, (gpu_div & ~0xfu) | 1);
	put(&gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr | CBCR_ENABLE);
	put(&gcc, "debug mux", GCC_DEBUG_MUX, (mux & ~0x3ffu) | GCC_DEBUG_MUX_GPUCC);
	put(&gcc, "debug divider", GCC_DEBUG_DIV, (div & ~0xfu) | 1);
	put(&gcc, "debug input", GCC_DEBUG_CBCR, cbcr | CBCR_ENABLE);
	put(&gcc, "crystal/4", GCC_XO_DIV4_CBCR, base | CBCR_ENABLE);
	/* a counter whose input stands still keeps its last count: the two counts differ only if the clock runs */
	brief = count_clock(MEASURE_BRIEF);
	full = brief == MEASURE_FAILED ? MEASURE_FAILED : count_clock(MEASURE_FULL);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control);
	put(&gcc, "crystal/4", GCC_XO_DIV4_CBCR, base);
	put(&gcc, "debug input", GCC_DEBUG_CBCR, cbcr);
	put(&gcc, "debug divider", GCC_DEBUG_DIV, div);
	put(&gcc, "debug mux", GCC_DEBUG_MUX, mux);
	put(&gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr);
	put(&gpucc, "debug divider", GPUCC_DEBUG_DIV, gpu_div);
	put(&gpucc, "debug mux", GPUCC_DEBUG_MUX, gpu_mux);

	if (full == MEASURE_FAILED) {
		return MEASURE_FAILED;
	}
	if (full == brief) {
		return 0;
	}
	/* the vendor's formula; times 4 for the two dividers on the way to the counter */
	return (uint32_t)(((uint64_t)full * 10 + 15) * 4800000 / ((uint64_t)MEASURE_FULL * 10 + 35) * 4);
}

static uint32_t
measure_quietly(uint32_t select)
{
	uint32_t hz;

	quiet = true;
	hz = measure(select);
	quiet = false;
	return hz;
}

/*
 * Measure the clocks step 5 has turned on. The crystal's comes first and aloud: its rate is known,
 * so it shows whether the counter can be believed; one that is off (the 3D core's) comes last.
 */
static bool
measure_clocks(void)
{
	static const struct {
		const char *name;
		uint32_t select;
	} clocks[] = {
		{ "cx_gmu (200 MHz was asked for)", GPUCC_DEBUG_CX_GMU }, { "hub_cx_int (from 150 MHz)", GPUCC_DEBUG_HUB_CX_INT },
		{ "hub_aon", GPUCC_DEBUG_HUB_AON }, { "cb", GPUCC_DEBUG_CB }, { "cxo_aon", GPUCC_DEBUG_CXO_AON },
		{ "gx_gmu (should be off)", GPUCC_DEBUG_GX_GMU }, { "ahb, THE ONE IN QUESTION,", GPUCC_DEBUG_AHB },
	};
	uint32_t hz, ahb_hz = MEASURE_FAILED;

	announce("measure the GPU block's clocks with the SoC's frequency counter (the debug registers of gcc and of "
	    "gpucc)");
	hz = measure(GPUCC_DEBUG_CXO);
	if (hz == MEASURE_FAILED) {
		printf("adreno: %u: the counter did not finish: it cannot be used as it is set up here\n", step);
		return false;
	}
	printf("adreno: %u: measured: cxo runs at %u Hz (the crystal: 19200000)\n", step, hz);
	if (hz < 18600000 || hz > 19800000) {
		printf("adreno: %u: the counter does not show the crystal's rate: nothing it says can be used\n", step);
		return false;
	}
	for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		hz = measure_quietly(clocks[i].select);
		if (hz == MEASURE_FAILED) {
			printf("adreno: %u: measured: %s: the counter did not finish\n", step, clocks[i].name);
		} else {
			printf("adreno: %u: measured: %s runs at %u Hz\n", step, clocks[i].name, hz);
		}
		if (clocks[i].select == GPUCC_DEBUG_AHB) {
			ahb_hz = hz;
		}
	}
	if (ahb_hz != MEASURE_FAILED && ahb_hz >= 1000000) {
		printf("adreno: %u: THE REGISTER BUS OF THE GPU BLOCK HAS ITS CLOCK, whatever its control register says\n", step);
		return true;
	}
	/* for study: what else is there in the clock controller that could be its switch */
	printf("adreno: %u: the register bus of the GPU block has no clock; what is not 0 in gpucc 0x1000..0x15fc:\n", step);
	for (uint32_t offset = 0x1000; offset < 0x1600; offset += 16) {
		uint32_t row[4] = { rd(gpucc.base + offset), rd(gpucc.base + offset + 4), rd(gpucc.base + offset + 8),
			            rd(gpucc.base + offset + 12) };

		if (row[0] | row[1] | row[2] | row[3]) {
			printf("adreno: %u: gpucc %#x: %#x %#x %#x %#x\n", step, gpucc.phys + offset, row[0], row[1], row[2],
			    row[3]);
		}
	}
	return false;
}

/*
 * What every later step stands on: CX powered, the GMU's clock running by its control register,
 * and the register bus's clock running by measurement (see above).
 */
static bool
cx_ready(void)
{
	uint32_t gmu_clock, ahb_hz;

	if (!gpucc_answers()) {
		return false;
	}
	gmu_clock = rd(gpucc.base + GPUCC_CX_GMU_CBCR);
	if (!cx_is_on() || (gmu_clock & (CBCR_ENABLE | CBCR_OFF)) != CBCR_ENABLE) {
		printf("adreno: %u: needs CX on (it is %s) and the GMU's clock running (cx_gmu %#x): steps 4 and 5\n", step,
		    cx_is_on() ? "on" : "off", gmu_clock);
		return false;
	}
	ahb_hz = measure_quietly(GPUCC_DEBUG_AHB);
	if (ahb_hz == MEASURE_FAILED) {
		printf("adreno: %u: the frequency counter did not finish (step 5 shows whether it works)\n", step);
	} else {
		printf("adreno: %u: the GPU block's register bus clock (ahb) measures %u Hz\n", step, ahb_hz);
	}
	if (ahb_hz == MEASURE_FAILED || ahb_hz < 1000000) {
		printf("adreno: %u: without that clock a register of the GPU block would not answer: not touching it\n", step);
		return false;
	}
	return true;
}

/* ---- step 6: the first words from the GPU block ------------------------------------------------------- */

/*
 * dt: qcom,gmu "kgsl_gmu_reg" at 0x3d6a000, 0x34000 long. Offsets in a6xx_gmu.xml are in words.
 */
static struct block gmu = { "gmu", 0, 0x34000 };                        /* soc: adreno { } gmu */
#define GMU_WORD(n)             (4u * (n))
#define GMU_DTCM                GMU_WORD(0x1c00)        /* the processor's 16K of data memory (its code: 0x0c00) */
#define GMU_DTCM_VERSIONS       GMU_WORD(0x1c00 + 0xff8) /* five words where loaded firmware carries its versions */
#define GMU_CM3_SYSRESET        GMU_WORD(0x5000)        /* 1: the processor is held in reset */
#define GMU_CM3_BOOT_CONFIG     GMU_WORD(0x5001)
#define GMU_CM3_FW_INIT_RESULT  GMU_WORD(0x501c)        /* 0xbabeface once firmware has started */
#define GMU_CM3_CFG             GMU_WORD(0x502d)
#define GMU_ALWAYS_ON_COUNTER_L GMU_WORD(0x5088)        /* counts the 19.2 MHz crystal */
#define GMU_ALWAYS_ON_COUNTER_H GMU_WORD(0x5089)
#define GMU_SPTPRAC_PWR_CLK_STATUS GMU_WORD(0x50d0)     /* bit 6: the 3D core has no power, bit 7: no clock */
#define GMU_RPMH_POWER_STATE    GMU_WORD(0x50ec)
#define GMU_HFI_CTRL_STATUS     GMU_WORD(0x5180)
#define GMU_HFI_VERSION_INFO    GMU_WORD(0x5181)
#define GMU_GENERAL_7           GMU_WORD(0x51cc)
#define GMU_AO_HOST_INTERRUPT_STATUS GMU_WORD(0x9305)
#define GMU_RSCC_CONTROL_ACK    GMU_WORD(0x9308)
#define GMU_AO_GPU_CX_BUSY_STATUS GMU_WORD(0x930c)
#define GMU_AHB_FENCE_STATUS    GMU_WORD(0x9313)

/*
 * dt: qcom,kgsl-3d0 "kgsl_3d0_reg_memory" at 0x3d00000 is the 3D core, and without power (the GMU
 * gives it) not to be touched -- except its bus interface ("GBIF", words 0x3c00 on in a6xx.xml),
 * which is in the CX half: the vendor's driver writes GBIF_HALT before it starts the GMU.
 * "cx_misc" at 0x3d9e000 is a page of odds and ends in the CX half.
 */
static struct block gbif = { "gbif", 0, 0x1000 };                       /* the 3D core's block + 4 * 0x3c00 */
#define GBIF_SCACHE_CNTL0       (4 * 0x01)
#define GBIF_HALT               (4 * 0x45)
#define GBIF_HALT_ACK           (4 * 0x46)
static struct block cx_misc = { "cx_misc", 0, 0x1000 };                 /* soc: adreno { } cx_misc */
#define CX_MISC_SYSTEM_CACHE_CNTL_0 (4 * 1)
#define CX_MISC_SYSTEM_CACHE_CNTL_1 (4 * 2)

static bool
step_first_words(void)
{
	uint64_t start, nanos;
	uint32_t before, hz;

	if (!cx_ready()) {
		return false;
	}
	announce("read registers of the GMU: the first words from the GPU block itself");
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	get(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG);
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "cm3_cfg", GMU_CM3_CFG);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	get(&gmu, "general_7", GMU_GENERAL_7);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
	get(&gmu, "always_on_counter_h", GMU_ALWAYS_ON_COUNTER_H);
	get(&gmu, "always_on_counter_l", GMU_ALWAYS_ON_COUNTER_L);
	start = mach_absolute_time();
	before = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L);
	sleep_ms(10);
	hz = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L) - before;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	hz = nanos ? (uint32_t)((uint64_t)hz * NSEC_PER_SEC / nanos) : 0;
	printf("adreno: %u: the GMU's counter counts at %u Hz: %s\n", step, hz, hz > 18000000 && hz < 20500000 ?
	    "the 19.2 MHz crystal: THE GPU BLOCK IS ALIVE" : "not the crystal's 19.2 MHz (firmware may start it): see the rest");
	for (uint32_t i = 0; i < 5; i++) {
		get(&gmu, "dtcm, where firmware has its versions", GMU_DTCM_VERSIONS + 4 * i);
	}

	announce("read the GPU's bus interface and the CX odds and ends");
	get(&gbif, "scache_cntl0", GBIF_SCACHE_CNTL0);
	get(&gbif, "halt", GBIF_HALT);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	get(&cx_misc, "system_cache_cntl_0", CX_MISC_SYSTEM_CACHE_CNTL_0);
	get(&cx_misc, "system_cache_cntl_1", CX_MISC_SYSTEM_CACHE_CNTL_1);
	return true;
}

/* ---- step 7: the GMU's channel to RPMh ----------------------------------------------------------------- */

/*
 * dt: qcom,kgsl-3d0 "rscc" at 0x3de0000: the same kind of command slots through which this
 * kernel asks RPMh for the touch screen's supply, but the GMU's own; through them its firmware
 * raises the 3D core's rail. Offsets in words: a6xx_gmu.xml, domain A6XX_RSCC.
 */
static struct block rscc = { "rscc", 0, 0x2000 };                       /* soc: adreno { } rscc */
#define RSCC_RSC_STATUS0_DRV0   (4 * 0x004)
#define RSCC_PDC_SLAVE_ID_DRV0  (4 * 0x00b)
#define RSCC_SEQ_BUSY_DRV0      (4 * 0x101)
#define RSCC_SEQ_MEM_0_DRV0     (4 * 0x180)
#define RSCC_TCS0_DRV0_STATUS   (4 * 0x346)
#define RSCC_ASLEEP             (1u << 16)      /* of rsc_status0: handed over to the always-on sequencer */
#define RSCC_DRV_CONFIG         0x00c
#define RSCC_SLOTS              0xd00           /* +0 interrupts enabled, +4 pending */
#define RSCC_SLOT_SIZE          0x2a0

/*
 * The channel's state and its four command slots (Linux's rpmh-rsc.c: slot n at 0xd00 + 0x2a0 n:
 * +0x10 commands whose completion is waited for, +0x14 control, +0x18 idle, +0x1c commands
 * enabled, then 20 bytes a command from +0x30: number, address, data, status).
 */
static void
rscc_show(void)
{
	get(&rscc, "drv config", RSCC_DRV_CONFIG);
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "slots' interrupts enabled", RSCC_SLOTS);
	get(&rscc, "slots' interrupts pending", RSCC_SLOTS + 4);
	for (uint32_t slot = 0; slot < 4; slot++) {
		vm_offset_t at = rscc.base + RSCC_SLOTS + RSCC_SLOT_SIZE * slot;

		printf("adreno: %u: rscc slot %u: wait %#x, control %#x, idle %#x, enabled %#x; commands (number, address, data, "
		    "status):\n", step, slot, rd(at + 0x10), rd(at + 0x14), rd(at + 0x18), rd(at + 0x1c));
		printf("adreno: %u:   %x %x %x %x | %x %x %x %x | %x %x %x %x | %x %x %x %x\n", step,
		    rd(at + 0x30), rd(at + 0x34), rd(at + 0x38), rd(at + 0x3c), rd(at + 0x44), rd(at + 0x48), rd(at + 0x4c),
		    rd(at + 0x50), rd(at + 0x58), rd(at + 0x5c), rd(at + 0x60), rd(at + 0x64), rd(at + 0x6c), rd(at + 0x70),
		    rd(at + 0x74), rd(at + 0x78));
	}
}

static bool
step_rscc(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the GMU's RPMh channel");
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0);
	get(&rscc, "tcs0_drv0_status", RSCC_TCS0_DRV0_STATUS);
	get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
	return true;
}

/* ---- steps 8 and 9: the SMMU --------------------------------------------------------------------------- */

/*
 * dt: kgsl-smmu@3da0000 (qcom,qsmmu-v500: an Arm MMU-500), 0x20000 long, with "qcom,skip-init":
 * the vendor's driver leaves its stream table as it finds it. Its streams (dt: qcom,kgsl-iommu
 * and qcom,gmu, "iommus"): 0 the GPU, 1 its low-priority twin, 2 secure content, 5 the GMU.
 * The global registers here are the ones the hypervisor imitates; offsets: arm-smmu.h.
 */
static struct block smmu = { "smmu", 0, 0x20000 };                      /* soc: adreno { } smmu */
#define SMMU_IDR2               0x028
#define SMMU_IDR7               0x03c

static uint32_t smmu_page, smmu_pages, smmu_contexts, smmu_matches;

/* The layout of the SMMU's register space from its ID registers; false if it is not what the device tree says. */
static bool
smmu_layout(void)
{
	uint32_t idr0 = get(&smmu, "idr0", SMMU_IDR0), idr1 = get(&smmu, "idr1", SMMU_IDR1);

	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	smmu_contexts = idr1 & 0xff;
	smmu_matches = idr0 & 0xff;
	printf("adreno: %u: SMMU: %u stream match registers, %u contexts, %u pages of %#x before the contexts' own\n", step,
	    smmu_matches, smmu_contexts, smmu_pages, smmu_page);
	if (2 * smmu_pages * smmu_page != smmu.size) {
		printf("adreno: %u: that makes %#x of registers, the device tree says %#x: not reading further\n", step,
		    2 * smmu_pages * smmu_page, smmu.size);
		return false;
	}
	return true;
}

static bool
step_smmu(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the ID registers of the GPU's SMMU: global registers, which the hypervisor answers for");
	if (!smmu_layout()) {
		return false;
	}
	get(&smmu, "idr2", SMMU_IDR2);
	get(&smmu, "idr7", SMMU_IDR7);
	get(&smmu, "scr0", SMMU_SCR0);
	get(&smmu, "sgfsr", SMMU_SGFSR);

	announce("read the SMMU's stream table and the kinds of its contexts, as the boot loader and hypervisor left them");
	for (uint32_t i = 0; i < smmu_matches && i < 16; i++) {
		get(&smmu, "smr", SMMU_SMR(i));
		get(&smmu, "s2cr", SMMU_S2CR(i));
	}
	for (uint32_t i = 0; i < smmu_contexts && i < 16; i++) {
		get(&smmu, "cbar", smmu_page + SMMU_CBAR(i));
	}
	return true;
}

/*
 * Only context 0, the one both the vendor's driver and Linux give the GPU itself: of the others
 * at least one belongs to TrustZone (secure content), and not all can be expected to answer.
 */
static bool
step_smmu_context(void)
{
	uint32_t context;

	if (!cx_ready()) {
		return false;
	}
	announce("read translation context 0 of the SMMU: registers of the hardware itself, not the hypervisor's");
	if (!smmu_layout()) {
		return false;
	}
	context = smmu_pages * smmu_page;
	get(&smmu, "cb0 sctlr", context + SMMU_CB_SCTLR);
	get(&smmu, "cb0 ttbr0, low", context + SMMU_CB_TTBR0);
	get(&smmu, "cb0 ttbr0, high", context + SMMU_CB_TTBR0 + 4);
	get(&smmu, "cb0 tcr", context + SMMU_CB_TCR);
	get(&smmu, "cb0 fsr", context + SMMU_CB_FSR);
	return true;
}

/* ---- step 10: the GMU's memory -------------------------------------------------------------------------- */

/*
 * Firmware is loaded by writing it through these registers into the processor's memory while
 * the processor is held in reset (a6xx_gmu_fw_load). Two words of data memory go there and back,
 * and what was there is put back.
 */
static bool
step_gmu_memory(void)
{
	static const uint32_t pattern[2] = { 0x600d0001, 0x0a110002 };
	uint32_t was[2], back[2];

	if (!cx_ready()) {
		return false;
	}
	announce("hold the GMU's processor in reset, write two words into its data memory (the GMU's block + 0x7000), read them back");
	if (get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT) == 0xbabeface) {
		printf("adreno: %u: firmware is running in the GMU: leaving its memory alone\n", step);
		return false;
	}
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	for (int i = 0; i < 2; i++) {
		was[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, pattern[i]);
	}
	for (int i = 0; i < 2; i++) {
		back[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, was[i]);
	}
	printf("adreno: %u: the GMU's memory %s\n", step, back[0] == pattern[0] && back[1] == pattern[1] ?
	    "TAKES WHAT IS WRITTEN: its firmware can be loaded" : "does not hold what was written");
	return back[0] == pattern[0] && back[1] == pattern[1];
}

/* ---- memory the GPU block reaches ------------------------------------------------------------------- */

/*
 * Whatever in the GPU block reads or writes memory -- the GMU's processor, later the 3D core --
 * does it through the SMMU, which makes of the address it uses ("the GPU's address" below) a
 * physical one by walking page tables of ours, as a processor's MMU does: here always three
 * levels of 4K pages, 39 bits of address (dt: qcom,use-3-lvl-tables). The SMMU has seven such
 * translations ("contexts") and a table of which stream of requests -- 0 is the 3D core, 5 the
 * GMU (dt: iommus) -- goes through which. Formats and the order of programming: Linux
 * drivers/iommu/io-pgtable-arm.c and arm-smmu.c.
 */
#define PTE_TABLE               3ull
#define PTE_PAGE                3ull
#define PTE_CACHED              (1ull << 2)     /* memory attribute 1 of SMMU_MAIR0; without it 0, uncached */
#define PTE_UNPRIVILEGED        (1ull << 6)     /* the 3D core's accesses are; the GMU's are not */
#define PTE_SHARED              (2ull << 8)
#define PTE_ACCESSED            (1ull << 10)
#define PTE_NOT_GLOBAL          (1ull << 11)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_GMU                 (PTE_SHARED | PTE_ACCESSED | PTE_NOT_GLOBAL)

#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_STREAM_MASK        0x400           /* dt: the second cell of every "iommus" of this SMMU */
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12) /* on; faults recorded, no interrupt */

/* Push what this processor has written to a stretch of memory out of its cache, and forget it: the GPU block reads memory. */
static void
to_memory(vm_offset_t start, vm_size_t size)
{
	hakios_cache_flush(start, start + size);
	hakios_barrier();
}

#define SPACE_TABLES            1024            /* 2 GB of addresses, were they all in use */

#include "adreno_space.h"

/* Memory of ours that the GPU block sees at an address of its own. */
struct gpu_block {
	uint64_t address;               /* the GPU's */
	uint32_t size;
	vm_offset_t memory;             /* ours */
};

static bool
block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes)
{
	block->address = address;
	block->size = (size + 4095) & ~4095u;
	if (kmem_alloc(kernel_map, &block->memory, round_page(block->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (!space_map(space, address + offset, kvtophys(block->memory + offset), attributes)) {
			return false;
		}
	}
	to_memory(block->memory, block->size);
	printf("adreno: %u: %s sees %#llx..%#llx in memory of ours (%#llx)\n", step, space->name, address,
	    address + block->size - 1, kvtophys(block->memory));
	return true;
}

/*
 * A second view of a block without this processor's cache in between, for memory that both
 * sides write a word at a time. Only blocks of one page of ours: those are in one piece.
 */
static vm_offset_t
block_uncached(const struct gpu_block *block)
{
	uint64_t phys = kvtophys(block->memory);

	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (kvtophys(block->memory + offset) != phys + offset) {
			return 0;
		}
	}
	return ml_io_map_wcomb(phys, block->size);
}

static uint32_t
smmu_context(const struct gpu_space *space)
{
	return (smmu_pages + space->context) * smmu_page;
}

/* What a context has recorded of a request it could not serve. */
static bool
space_faulted(const struct gpu_space *space)
{
	uint32_t context = smmu_context(space), status = rd(smmu.base + context + SMMU_CB_FSR);

	if ((status & SMMU_FSR_ALL) == 0) {             /* bits 10:9 only tell the format of the syndrome */
		return false;
	}
	printf("adreno: %u: THE SMMU REFUSED %s: status %#x, address %#llx, syndrome %#x\n", step, space->name, status,
	    (uint64_t)rd(smmu.base + context + SMMU_CB_FAR + 4) << 32 | rd(smmu.base + context + SMMU_CB_FAR),
	    rd(smmu.base + context + SMMU_CB_FSYNR0));
	return true;
}

/*
 * One more stream through a context that is on. A match is taken only as the device tree has
 * it, a stream and the mask 0x400: one entry for streams 0 and 1 (mask 0x401) reads back 0.
 */
static bool
space_stream(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context) {
		printf("adreno: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	return true;
}

/* Give a context our tables and send a stream through it; `match` is the entry of the stream table to use. */
static bool
space_on(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	uint32_t context = smmu_context(space);
	uint64_t root = space->tables[0].phys | (uint64_t)space->context << 48;        /* tagged with the context's number */

	for (uint32_t i = 0; i < space->table_count; i++) {
		to_memory((vm_offset_t)space->tables[i].table, 4096);
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, 0);
	put(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	put(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	put(&smmu, "cb tcr2", context + SMMU_CB_TCR2, SMMU_TCR2);
	put(&smmu, "cb tcr", context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0, (uint32_t)root);
	put(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	put(&smmu, "cb ttbr1, low", context + SMMU_CB_TTBR1, 0);
	put(&smmu, "cb ttbr1, high", context + SMMU_CB_TTBR1 + 4, 0);
	put(&smmu, "cb mair0", context + SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&smmu, "cb mair1", context + SMMU_CB_MAIR1, 0);
	put(&smmu, "cb fsr", context + SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, space->context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		printf("adreno: %u: the SMMU does not finish forgetting old translations (%#x)\n", step,
		    rd(smmu.base + context + SMMU_CB_TLBSTATUS));
		return false;
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);

	/* the global ones are the hypervisor's to grant: see what it made of them */
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context ||
	    (get(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context)) & 0x30000) != (SMMU_CBAR_STAGE_1 & 0x30000) ||
	    !(get(&smmu, "cb sctlr", context + SMMU_CB_SCTLR) & 1) ||
	    get(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0) != (uint32_t)root ||
	    get(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		printf("adreno: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	get(&smmu, "cb tcr", context + SMMU_CB_TCR);
	get(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context));
	get(&smmu, "cb tcr2", context + SMMU_CB_TCR2);
	get(&smmu, "cb fsr", context + SMMU_CB_FSR);
	get(&smmu, "sgfsr", SMMU_SGFSR);
	return true;
}

/* A stream goes nowhere again, and its context translates nothing. */
static void
space_off(struct gpu_space *space, uint32_t match)
{
	put(&smmu, "smr", SMMU_SMR(match), 0);
	put(&smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
	put(&smmu, "cb sctlr", smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/* ---- step 11: TrustZone -------------------------------------------------------------------------------- */

/*
 * The 3D core comes out of reset in "secure" mode, and on a phone only TrustZone lets it out: it
 * does when handed the vendor's signed zap shader to authenticate (a6xx_gpu.c: a6xx_hw_init;
 * qcom_scm.c: qcom_scm_pas_*; the GPU is image 13). Whether it will do that for this kernel
 * decides whether there can be a GPU at all. Questions that pass no memory show whether it
 * listens: the one Linux asks before anything else (is the call "is this call available"
 * available), whether the calls that authenticate an image are, and which images it says it
 * "supports". The last is asked of the GPU's and, for comparison, of images this phone is known
 * to start that way (dt: qcom,pas-id of the audio, modem and video firmware): no GPU driver asks
 * it, Linux's or the vendor's, so what the answer for the GPU means is not known beforehand.
 * A call is an SMC, which the hypervisor passes on; convention: qcom_scm-smc.c.
 */
#define PAS_GPU                 13

/* One call. What TrustZone returns: 0 or an error of its own, and a word of answer. */
static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer)
{
	int result;

	printf("adreno: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	hold(true);
	result = hakios_scm_call(function, arguments, first, second, third, answer);
	if (result == SCM_GAVE_UP) {
		printf("adreno: %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf("adreno: %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

static bool
step_trustzone(void)
{
	static const struct {
		const char *name;
		uint32_t id;
	} images[] = { { "audio", 1 }, { "modem", 4 }, { "video", 9 }, { "GPU zap shader", PAS_GPU } };
	uint64_t answer = 0, how = SCM_FAST | SCM_64 | SCM_SIP;
	uint32_t fast[4] = { 0 }, slow[4] = { 0 };

	announce("ask TrustZone what Linux asks it first: is the call \"is this call available\" available");
	if (scm("whether it can be asked", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE, 0,
	    0, &answer) != 0 || answer != 1) {
		how = SCM_FAST | SCM_SIP;       /* the same with 32-bit arguments, Linux's second try */
		if (scm("the same, the 32-bit way", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE,
		    0, 0, &answer) != 0 || answer != 1) {
			printf("adreno: %u: TrustZone does not answer the way it answers Linux\n", step);
			return false;
		}
	}

	announce("ask TrustZone whether it has the calls that authenticate a firmware image");
	scm("for the call that takes an image's signature", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_INIT_IMAGE, 0, 0, &answer);
	scm("for the call that authenticates and starts an image", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_AUTH_AND_RESET, 0, 0, &answer);

	announce("ask TrustZone which images it \"supports\": three this phone starts through it, and the GPU's; each asked "
	    "both ways, at once and (as Linux does) as a call that may be preempted");
	for (unsigned i = 0; i < 4; i++) {
		answer = 0;
		fast[i] = scm(images[i].name, how | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0, 0, &answer) == 0 && answer;
		answer = 0;
		slow[i] = scm(images[i].name, (how & ~SCM_FAST) | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0,
		    0, &answer) == 0 && answer;
	}
	printf("adreno: %u: \"supported\", asked at once / as Linux asks: audio %u/%u, modem %u/%u, video %u/%u, GPU %u/%u\n",
	    step, fast[0], slow[0], fast[1], slow[1], fast[2], slow[2], fast[3], slow[3]);
	printf("adreno: %u: %s\n", step, fast[3] || slow[3] ? "TrustZone lists the GPU's zap shader" :
	    fast[0] || slow[0] || fast[1] || slow[1] || fast[2] || slow[2] ?
	    "TrustZone lists others but not the GPU's: step 12 will show whether that matters" :
	    "TrustZone lists none, not even those the phone starts: this question tells nothing here");
	return true;
}

/* ---- step 12: the zap shader's signature ----------------------------------------------------------------- */

/*
 * A file of the small image that travels with the kernel -- userland/build.sh puts what is in
 * fw-gpu/ into its directory fw/ -- found in the memory of the RAM disk itself: at this point of
 * the start that image is the root if there is no system image, and not mounted at all if there
 * is one (it is /dev/md1 then; see userland/src/stage0.c).
 */
static bool image_asked_quietly;        /* image_file() says nothing: is the file there at all */

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *
image_file(const char *directory, const char *name, uint64_t *size)
{
	int disk = -1;
	const uint8_t *data = hakios_image_file(directory, name, size, &disk);  /* (board/image.c) */

	if (data != NULL) {
		if (!image_asked_quietly) {
			printf("adreno: %u: %s/%s: %llu bytes in the image of /dev/md%d\n", step, directory, name, *size, disk);
		}
		return data;
	}
	if (!image_asked_quietly) {
		printf("adreno: %u: no %s/%s in the small image: put the phone's /vendor/firmware/%s into fw-gpu/ and run "
		    "userland/build.sh\n", step, directory, name, name);
	}
	return NULL;
}

/*
 * The first of the three calls with which Linux has a zap shader loaded (mdt_loader.c:
 * qcom_mdt_pas_init, qcom_scm.c: qcom_scm_pas_init_image): TrustZone is given the image's header --
 * the ELF header and the block of hashes and certificates, which is all of the file a660_zap.mdt
 * -- and checks the signature. Nothing of the GPU is involved, so it can be asked now. The other
 * two (where the image will be, and "authenticate and start") need the 3D core powered.
 *
 * The header goes in memory of ours, page-aligned and in one piece. Qualcomm's note at that
 * call says that for these calls the hypervisor itself arranges TrustZone's access to the memory
 * ("creates SHM bridges on behalf of Linux"), and that TrustZone protects the memory while it
 * works: so it is not touched again here, and never freed.
 */
/* The zap shader's header in a page of ours, as TrustZone wants it; where that page is in physical memory. */
static bool
zap_header(uint64_t *phys)
{
	const uint8_t *header;
	vm_offset_t page = 0;
	uint64_t size = 0;
	uint32_t segments, hashes;

	header = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", "a660_zap.mdt", &size);
	if (header == NULL) {
		return false;
	}
	/* a 32-bit ELF: the count of segments at 44, the table of them at 52, 32 bytes each, the file size of one at +16 */
	if (size < 52 + 2 * 32 || size > PAGE_SIZE) {
		printf("adreno: %u: that is not such a header (%llu bytes)\n", step, size);
		return false;
	}
	segments = header[44] | header[45] << 8;
	if (memcmp(header, "\177ELF\1", 5) != 0 || segments < 2) {
		printf("adreno: %u: that is not such a header (%02x %02x %02x %02x, %u segments)\n", step, header[0], header[1],
		    header[2], header[3], segments);
		return false;
	}
	memcpy(&hashes, header + 52 + 32 + 16, sizeof(hashes));
	printf("adreno: %u: an ELF header of %u segments, %u bytes with its table, then %llu bytes; by the table, %u of hashes\n",
	    step, segments, 52 + 32 * segments, size - (52 + 32 * segments), hashes);
	if (52 + 32 * segments + (uint64_t)hashes != size) {
		printf("adreno: %u: the file is not the header followed by the hashes alone: not what TrustZone takes\n", step);
		return false;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("adreno: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, header, size);
	to_memory(page, PAGE_SIZE);             /* TrustZone reads memory, not this processor's cache */
	*phys = kvtophys(page);
	return true;
}

static bool
step_zap_signature(void)
{
	uint64_t header = 0, answer = ~0ull;
	int32_t result;

	announce("find the zap shader's header, fw/a660_zap.mdt, in the small image that came with the kernel");
	if (!zap_header(&header)) {
		return false;
	}
	announce("hand the header to TrustZone to check its signature (image 13); a call that may be preempted, as Linux's is");
	result = scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer);
	if (result == 0 && answer == 0) {
		printf("adreno: %u: TRUSTZONE ACCEPTS THE ZAP SHADER'S SIGNATURE FROM THIS KERNEL\n", step);
		return true;
	}
	printf("adreno: %u: TrustZone does not take it: the call returns %d, its answer is %#llx\n", step, result, answer);
	return false;
}

/* ---- step 13: memory for the GMU ------------------------------------------------------------------------ */

/*
 * The GMU is a Cortex-M3 with 16K of code memory and 16K of data memory of its own (written
 * through registers, step 10); the rest of its firmware and everything it shares with us it
 * reaches through the SMMU, at addresses the firmware file names: a file of blocks, each "this
 * goes at address A" or, with no data, "I need N bytes at address A" (vendor's
 * adreno_a6xx_gmu.c: a6xx_gmu_parse_fw, a6xx_gmu_load_fw). Besides those, where the vendor's
 * driver puts them: 16K for the firmware's log and a page for the table and queues of the
 * message protocol ("HFI").
 */
#define GMU_ITCM_ADDRESS        0x00000000u
#define GMU_DTCM_ADDRESS        0x10004000u     /* a6xx_gmu_fw_load: the 650 family's */
#define GMU_TCM_SIZE            0x4000u
#define GMU_LOG_ADDRESS         0x60002000u     /* after the two pages the firmware asks for at 0x60000000 */
#define GMU_LOG_SIZE            0x4000u
#define GMU_HFI_ADDRESS         0x60006000u
#define GMU_STREAM              5
#define GMU_MATCH               1               /* entry of the stream table; 0 is kept for the 3D core */

struct gmu_firmware_block {
	uint32_t address, size, type, value;
};
#define GMU_FIRMWARE_NEEDS      1               /* types of blocks without data: memory wanted, value = bytes */
#define GMU_FIRMWARE_NEEDS_KEPT 7

static struct gpu_space gmu_space = { .name = "the GMU", .context = 1 };
static struct gpu_block gmu_blocks[12], gmu_log, gmu_hfi;
static unsigned gmu_block_count;
static const uint8_t *gmu_firmware;
static uint64_t gmu_firmware_size;
static bool gmu_space_is_on, gmu_runs, gmu_talks, core_is_on, rsc_awake, cx_off;
static void gmu_post_mortem(void);

static bool
in_tcm(uint32_t address)
{
	return address - GMU_ITCM_ADDRESS < GMU_TCM_SIZE || address - GMU_DTCM_ADDRESS < GMU_TCM_SIZE;
}

static bool
step_gmu_space(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("find the GMU's firmware, fw/a660_gmu.bin, in the small image, and make the memory it asks for");
	gmu_firmware = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", "a660_gmu.bin", &gmu_firmware_size);
	if (gmu_firmware == NULL) {
		return false;
	}
	for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
		struct gmu_firmware_block block;

		memcpy(&block, gmu_firmware + at, sizeof(block));
		at += sizeof(block) + block.size;
		if (at > gmu_firmware_size) {
			printf("adreno: %u: the file ends inside a block\n", step);
			return false;
		}
		if (block.size != 0 || (block.type != GMU_FIRMWARE_NEEDS && block.type != GMU_FIRMWARE_NEEDS_KEPT) ||
		    in_tcm(block.address)) {
			continue;
		}
		if (gmu_block_count == sizeof(gmu_blocks) / sizeof(gmu_blocks[0]) || (block.address & 4095) ||
		    block.value > 0x100000 || !block_new(&gmu_space, &gmu_blocks[gmu_block_count++], block.address, block.value,
		    PTE_GMU)) {
			printf("adreno: %u: cannot make %#x bytes at %#x for the firmware\n", step, block.value, block.address);
			return false;
		}
	}
	if (!block_new(&gmu_space, &gmu_log, GMU_LOG_ADDRESS, GMU_LOG_SIZE, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_hfi, GMU_HFI_ADDRESS, PAGE_SIZE, PTE_GMU)) {
		return false;
	}

	announce("give the SMMU's context 1 these tables and send the GMU's requests (stream 5) through it: the first "
	    "writes to the SMMU, the global ones (cbar, cba2r, s2cr, smr) through the hypervisor");
	if (!smmu_layout()) {
		return false;
	}
	gmu_space_is_on = true;         /* whatever of it has been written by the time something fails is taken back */
	return space_on(&gmu_space, GMU_MATCH, GMU_STREAM);
}

/* ---- step 14: the GMU's firmware ----------------------------------------------------------------------- */

#define GMU_ITCM                GMU_WORD(0x0c00)

static bool
step_gmu_firmware(void)
{
	uint32_t wrong = 0;

	if (!cx_ready() || gmu_firmware == NULL) {
		return false;
	}
	announce("load the GMU's firmware: its first 16K of code and of data through the GMU's registers (its block "
	    "+ 0x3000 and + 0x7000), the rest into the memory just made");
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	for (int pass = 0; pass < 2; pass++) {
		for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
			struct gmu_firmware_block block;
			const uint8_t *data = gmu_firmware + at + sizeof(block);

			memcpy(&block, gmu_firmware + at, sizeof(block));
			at += sizeof(block) + block.size;
			if (block.size == 0) {
				continue;
			}
			/* the end is worked out in 64 bits: a block whose address and size wrap past 4 GB is not "inside the TCM" and is not written */
			if (in_tcm(block.address) && (uint64_t)block.address + block.size <= 0x100000000ull &&
			    in_tcm(block.address + block.size - 1)) {
				uint32_t registers = block.address < GMU_DTCM_ADDRESS ? GMU_ITCM + block.address - GMU_ITCM_ADDRESS :
				    GMU_DTCM + block.address - GMU_DTCM_ADDRESS;

				for (uint32_t offset = 0; offset + 4 <= block.size; offset += 4) {
					uint32_t word;

					memcpy(&word, data + offset, sizeof(word));
					if (pass == 0) {
						wr(gmu.base + registers + offset, word);
					} else if (rd(gmu.base + registers + offset) != word) {
						wrong++;
					}
				}
				if (pass == 1) {
					printf("adreno: %u: %#x bytes at the GMU's %#x, through its registers\n", step, block.size,
					    block.address);
				}
				continue;
			}
			for (unsigned i = 0; pass == 0 && i <= gmu_block_count; i++) {
				if (i == gmu_block_count) {
					printf("adreno: %u: the firmware has %#x bytes for %#x, where it asked for no memory\n", step,
					    block.size, block.address);
					return false;
				}
				/* (64-bit sum: with 32 bits a block that wraps would pass and the copy would run past the block's memory) */
				if (block.address >= gmu_blocks[i].address &&
				    (uint64_t)block.address + block.size <= gmu_blocks[i].address + gmu_blocks[i].size) {
					memcpy((void *)(gmu_blocks[i].memory + (block.address - gmu_blocks[i].address)), data, block.size);
					to_memory(gmu_blocks[i].memory, gmu_blocks[i].size);
					printf("adreno: %u: %#x bytes at the GMU's %#x, in memory\n", step, block.size, block.address);
					break;
				}
			}
		}
	}
	snprintf(last_write, sizeof(last_write), "step %u wrote the GMU's firmware into its code and data memory", step);
	if (wrong) {
		printf("adreno: %u: %u words of the GMU's own memory do not read back as written\n", step, wrong);
		return false;
	}
	printf("adreno: %u: THE GMU'S FIRMWARE IS LOADED; its versions, read back from the GMU: core %#x, power %#x, HFI %#x\n",
	    step, rd(gmu.base + GMU_DTCM_VERSIONS), rd(gmu.base + GMU_DTCM_VERSIONS + 8), rd(gmu.base + GMU_DTCM_VERSIONS + 16));
	return true;
}

/* ---- step 15: start the GMU ---------------------------------------------------------------------------- */

#define GMU_ICACHE_CONFIG       GMU_WORD(0x4c00)
#define GMU_DCACHE_CONFIG       GMU_WORD(0x4c01)
#define GMU_SYS_BUS_CONFIG      GMU_WORD(0x4c0f)
#define GMU_PWR_COL_INTER_FRAME_CTRL GMU_WORD(0x50c0)
#define GMU_RPMH_CTRL           GMU_WORD(0x50e8)
#define GMU_RPMH_CTRL_ALL       0xf11           /* the RPMh interface, and every vote the firmware may cast */
#define GMU_CX_FAL_INTF         GMU_WORD(0x50f0)
#define GMU_CX_FALNEXT_INTF     GMU_WORD(0x50f1)
#define GMU_PWR_COL_CP_MSG      GMU_WORD(0x5100)        /* at start: where the log is, and its pages - 1 */
#define GMU_PWR_COL_CP_RESP     GMU_WORD(0x5101)        /* ... and how far it was written before */
#define GMU_HFI_SFR_ADDR        GMU_WORD(0x5182)        /* at start: which GPU this is */
#define GMU_HFI_QTBL_INFO       GMU_WORD(0x5184)
#define GMU_HFI_QTBL_ADDR       GMU_WORD(0x5185)
#define GMU_HFI_CTRL_INIT       GMU_WORD(0x5186)
#define GMU_GMU2HOST_INTR_CLR   GMU_WORD(0x5191)
#define GMU_GMU2HOST_INTR_INFO  GMU_WORD(0x5192)        /* bit 0: a message for us; bit 31: the 3D core is ours */
#define GMU_HOST2GMU_INTR_SET   GMU_WORD(0x5194)        /* bit 0: a message for the GMU; bit 30, 31: see step 17 */
#define GMU_RSCC_CONTROL_REQ    GMU_WORD(0x9307)
#define GMU_AO_AHB_FENCE_CTRL   GMU_WORD(0x9310)
#define GMU_AHB_FENCE_RANGE_0   GMU_WORD(0x9311)
#define GMU_CHIP                (gpu_profile ? adreno642_gmu_chip_id(gpu_profile->chip_id) : 0x06035000)
#define GMU_STARTED_MASK        0x1ff           /* of fw_init_result, for firmware newer than core 0x20010004 */
#define GMU_STARTED             0x100
#define GMU_FAILED              0xe00

/* The table at the head of the HFI page and the three queues after it, as the vendor's driver lays them out. */
struct hfi_queue {
	uint32_t status, start, type, words, message_words, unused[5], read, write;
};
struct hfi_table {
	uint32_t version, words, first_queue, queue_words, queues, active_queues;
	struct hfi_queue queue[17];
};
#define HFI_QUEUES              3               /* 0: ours to the GMU; 1: its answers; 2: its debugging messages */
#define HFI_QUEUE_WORDS         1024
#define HFI_QUEUE_AT(n)         (((uint32_t)sizeof(struct hfi_table) + 15) / 16 * 16 + 4096 * (n))

static volatile struct hfi_table *hfi;  /* the uncached view */

/*
 * Everything the vendor's driver writes before it lets the processor go (a6xx_gmu_register_config,
 * a6xx_gmu_power_config), in its order; then out of reset (a6xx_gmu_device_start).
 */
static bool
step_gmu_start(void)
{
	static const uint8_t priority[HFI_QUEUES] = { 10, 10, 40 };
	uint32_t result = 0;

	if (!cx_ready() || !gmu_space_is_on) {
		return false;
	}
	hfi = (volatile struct hfi_table *)block_uncached(&gmu_hfi);
	if (hfi == NULL) {
		printf("adreno: %u: the page for the messages is not in one piece\n", step);
		return false;
	}
	hfi->words = sizeof(struct hfi_table) / 4;
	hfi->first_queue = 6;
	hfi->queue_words = sizeof(struct hfi_queue) / 4;
	hfi->queues = hfi->active_queues = HFI_QUEUES;
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].start = GMU_HFI_ADDRESS + HFI_QUEUE_AT(i);
		hfi->queue[i].type = i | (uint32_t)priority[i] << 8;
		hfi->queue[i].words = HFI_QUEUE_WORDS;
		hfi->queue[i].status = 1;
	}

	announce("tell the GMU where things are, by its registers: the message table, the log, which GPU this is; its "
	    "caches and its use of RPMh; then let its processor out of reset");
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		printf("adreno: %u: the GMU's processor is not held in reset: not configuring it while it runs\n", step);
		return false;
	}
	/*
	 * Our own leaving (gpu_block_stop) hands the GMU's RPMh channel to the always-on sequencer, and
	 * until it is taken back nothing the GMU asks of RPMh gets there: the vendor's
	 * a6xx_rscc_wakeup_sequence, before the firmware starts.
	 */
	rscc_show();
	if (rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 2);
		if (!wait_for(&gmu, GMU_RSCC_CONTROL_ACK, 2, 2, 100) || !wait_for(&rscc, RSCC_SEQ_BUSY_DRV0, ~0u, 0, 100)) {
			printf("adreno: %u: the GMU's RPMh channel does not wake\n", step);
		}
		get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	}
	rsc_awake = true;
	put(&gmu, "cx_falnext_intf", GMU_CX_FALNEXT_INTF, 1);
	put(&gmu, "cx_fal_intf", GMU_CX_FAL_INTF, 1);
	put(&gmu, "general_7", GMU_GENERAL_7, 1);
	put(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT, 0);
	put(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG, 2);
	put(&gmu, "hfi_qtbl_addr", GMU_HFI_QTBL_ADDR, GMU_HFI_ADDRESS);
	put(&gmu, "hfi_qtbl_info", GMU_HFI_QTBL_INFO, 1);
	put(&gmu, "ahb_fence_range_0", GMU_AHB_FENCE_RANGE_0, 1u << 31 | (0xa << 2) << 18 | 0x8a0);
	put(&gmu, "cm3_cfg", GMU_CM3_CFG, 0x4052);
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gmu, "pwr_col_cp_resp", GMU_PWR_COL_CP_RESP, 0);
	put(&gmu, "hfi_sfr_addr", GMU_HFI_SFR_ADDR, GMU_CHIP);
	put(&gmu, "pwr_col_cp_msg", GMU_PWR_COL_CP_MSG, GMU_LOG_ADDRESS | (GMU_LOG_SIZE / 4096 - 1));
	put(&gmu, "sys_bus_config", GMU_SYS_BUS_CONFIG, 1);
	put(&gmu, "icache_config", GMU_ICACHE_CONFIG, 1);
	put(&gmu, "dcache_config", GMU_DCACHE_CONFIG, 1);
	put(&gmu, "pwr_col_inter_frame_ctrl", GMU_PWR_COL_INTER_FRAME_CTRL, 0x9c40400);
	set(&gmu, "rpmh_ctrl", GMU_RPMH_CTRL, GMU_RPMH_CTRL_ALL);
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, 0xffffffff);

	gmu_runs = true;
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 0);
	for (int i = 0; i < 5000 && (result & GMU_STARTED_MASK) != GMU_STARTED && !(result & GMU_FAILED); i++) {
		sleep_us(100);
		result = rd(gmu.base + GMU_CM3_FW_INIT_RESULT);
	}
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	if (space_faulted(&gmu_space) || (result & GMU_STARTED_MASK) != GMU_STARTED) {
		printf("adreno: %u: the GMU's firmware does not come up\n", step);
		gmu_post_mortem();
		return false;
	}
	printf("adreno: %u: THE GMU'S FIRMWARE RUNS\n", step);
	return true;
}

/* ---- step 16: the GMU's way to RPMh, and its message queues ------------------------------------------------ */

/*
 * The GMU raises and drops the 3D core's supply by itself, through command slots of its own
 * (step 7) and a sequencer in the always-on part of the SoC, "PDC". On this SoC the always-on
 * processor programs the PDC; left to us are its two enabling registers and the GMU side's
 * little program (vendor's a6xx_load_pdc_ucode with pdc_in_aop, a6xx_load_rsc_ucode: after the
 * firmware has started and before the message queues are).
 */
static struct block pdc = { "pdc", 0, 0x10000 };        /* soc: adreno { } pdc (dt: qcom,gmu "kgsl_gmu_pdc_cfg") */
#define PDC_GPU_ENABLE          (4 * 0x1140)
#define PDC_GPU_SEQ_START_ADDR  (4 * 0x1148)
#define RSCC_PDC_SEQ_START_ADDR (4 * 0x008)
#define RSCC_PDC_MATCH_VALUE_LO (4 * 0x009)
#define RSCC_PDC_MATCH_VALUE_HI (4 * 0x00a)
#define RSCC_HIDDEN_TCS_CMD0_ADDR (4 * 0x00d)
#define RSCC_HIDDEN_TCS_CMD0_DATA (4 * 0x00e)
#define RSCC_OVERRIDE_START_ADDR (4 * 0x100)

static bool
step_gmu_queues(void)
{
	static const uint32_t program[5] = { 0xeaaae5a0, 0xe1a1ebab, 0xa2e0a581, 0xecac82e2, 0x0020edad };

	if (!cx_ready() || !gmu_runs) {
		return false;
	}
	announce("enable the GPU's part of the always-on sequencer (pdc: a part of the SoC not "
	    "touched before)");
	get(&pdc, "gpu_enable", PDC_GPU_ENABLE);
	get(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR);
	put(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR, 0);
	put(&pdc, "gpu_enable", PDC_GPU_ENABLE, 0x80000001);
	get(&pdc, "gpu_enable", PDC_GPU_ENABLE);

	announce("give the GMU's RPMh channel its sleep and wake program (rscc), unless it has it");
	if (get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0) == program[0] &&
	    get(&rscc, "hidden_tcs_cmd2_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 4) == 0x80000021) {
		goto programmed;
	}
	put(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0, 1u << 24);
	put(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0, 1);
	put(&rscc, "hidden_tcs_cmd0_data", RSCC_HIDDEN_TCS_CMD0_DATA, 0);
	put(&rscc, "hidden_tcs_cmd0_addr", RSCC_HIDDEN_TCS_CMD0_ADDR, 0);
	put(&rscc, "hidden_tcs_cmd1_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 2, 0);
	put(&rscc, "hidden_tcs_cmd1_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 4 * 2, 0);
	put(&rscc, "hidden_tcs_cmd2_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 4, 0x80000021);    /* a650 and later */
	put(&rscc, "hidden_tcs_cmd2_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 4 * 4, 0);
	put(&rscc, "override_start_addr", RSCC_OVERRIDE_START_ADDR, 0);
	put(&rscc, "pdc_seq_start_addr", RSCC_PDC_SEQ_START_ADDR, 0x4520);
	put(&rscc, "pdc_match_value_lo", RSCC_PDC_MATCH_VALUE_LO, 0x4510);
	put(&rscc, "pdc_match_value_hi", RSCC_PDC_MATCH_VALUE_HI, 0x4514);
	for (unsigned i = 0; i < 5; i++) {
		put(&rscc, "seq_mem_drv0", RSCC_SEQ_MEM_0_DRV0 + 4 * i, program[i]);
	}
	get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0);

programmed:
	announce("ask the GMU to start its message queues");
	put(&gmu, "hfi_ctrl_init", GMU_HFI_CTRL_INIT, 1);
	if (!wait_for(&gmu, GMU_HFI_CTRL_STATUS, 1, 1, 500)) {
		get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
		get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
		space_faulted(&gmu_space);
		printf("adreno: %u: the GMU does not start its message queues\n", step);
		return false;
	}
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	gmu_talks = true;
	printf("adreno: %u: THE GMU'S MESSAGE QUEUES ARE UP\n", step);
	return !space_faulted(&gmu_space);
}

/* ---- step 17: talk to the GMU; the 3D core powered ---------------------------------------------------------- */

/*
 * A message is words: the first says which (bits 7:0), how many words (15:8), a request or an
 * answer (19:16), and a number (31:20) that the answer repeats in its second word; the third word
 * of an answer is the GMU's verdict, 0 for done. Vendor's adreno_a6xx_hfi.c, Linux a6xx_hfi.c.
 */
#define HFI_BW_TABLE            3
#define HFI_PERF_TABLE          4
#define HFI_START               10
#define HFI_CORE_FW_START       14
#define HFI_GX_BW_PERF_VOTE     30
#define HFI_PREPARE_SLUMBER     33
#define HFI_ERROR               100
#define HFI_ANSWER              1               /* in bits 19:16 */
#define HFI_NO_INDEX            0xff

struct hfi_perf_table {
	uint32_t header, gpu_levels, gmu_levels;
	struct {
		uint32_t vote, acd, khz;
	} gpu[16];
	struct {
		uint32_t vote, khz;
	} gmu[4];
};
struct hfi_bw_table {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};

static uint32_t hfi_number;
static bool post_mortem_done;

/* Everything waiting in a queue of the GMU's; true if the answer to the message numbered `number` was among it. */
static bool
hfi_receive(unsigned which, uint32_t number, uint32_t *verdict)
{
	volatile struct hfi_queue *queue = &hfi->queue[which];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(which));
	bool answered = false;

	/*
	 * (at most as many messages as the queue holds: the write index is the GMU's, in memory it writes, and one that is not
	 * where a message ends -- of firmware that does not round to four words, or of a GMU that has gone wrong -- would
	 * never be reached)
	 */
	for (unsigned taken = 0; queue->read != queue->write; taken++) {
		uint32_t message[8] = { 0 }, at = queue->read % HFI_QUEUE_WORDS, words = data[at] >> 8 & 0xff;

		if (taken >= HFI_QUEUE_WORDS / 4) {
			printf("adreno: %u: the GMU's queue %u does not end where it says (read %u, written %u): no more read of it\n",
			    step, which, queue->read, queue->write);
			break;
		}

		for (uint32_t i = 0; i < words; i++) {
			if (i < 8) {
				message[i] = data[at];
			}
			at = (at + 1) % HFI_QUEUE_WORDS;
		}
		queue->read = (at + 3) / 4 * 4 % HFI_QUEUE_WORDS;
		if ((message[0] >> 16 & 0xf) == HFI_ANSWER && message[1] >> 20 == number) {
			/* (fewer than three words hold no verdict: the 0 in its place would be ours, not the GMU's yes) */
			*verdict = words >= 3 ? message[2] : ~0u;
			answered = true;
		} else {
			if ((message[0] & 0xff) == HFI_ERROR) {         /* vendor's adreno_a6xx_receive_err_req */
				/* (the GMU's bytes, not text of ours: what is not printable goes into the log as '?') */
				const uint8_t *bytes = (const uint8_t *)&message[2];
				char text[21];
				unsigned n;

				for (n = 0; n < sizeof(text) - 1 && bytes[n] != 0; n++) {
					text[n] = bytes[n] >= 0x20 && bytes[n] <= 0x7e ? (char)bytes[n] : '?';
				}
				text[n] = 0;
				printf("adreno: %u: THE GMU REPORTS AN ERROR: %u, %u, \"%s\"\n", step, message[1] >> 16,
				    message[1] & 0xffff, text);
			} else {
				printf("adreno: %u: the GMU says (queue %u, %u words): %#x %#x %#x %#x %#x %#x\n", step, which, words,
				    message[0], message[1], message[2], message[3], message[4], message[5]);
			}
		}
		if (words == 0) {
			break;
		}
	}
	return answered;
}

/* A word of the GMU's own data, by the GMU's address for it; only what lies in memory of ours. */
static uint32_t
gmu_data(uint32_t address)
{
	for (unsigned i = 0; i < gmu_block_count; i++) {
		if (address - (uint32_t)gmu_blocks[i].address < gmu_blocks[i].size - 3) {
			vm_offset_t at = gmu_blocks[i].memory + (address - (uint32_t)gmu_blocks[i].address);

			to_memory(at, 4);               /* what the GMU wrote, not what our cache remembers */
			return *(volatile uint32_t *)at;
		}
	}
	return 0xdeadbeef;
}

/*
 * What can be seen of a GMU that has stopped answering: the tail of its log (16 bytes an event:
 * which, the crystal's counter, two values; the firmware's function at 0x1a98; where it writes
 * next is in pwr_col_cp_resp), its record of what it was asked for and what it has (firmware
 * 1.8's data at 0x108454: +0x28 is what is in flight, +0x40.. what is in force), its RPMh
 * channel, and the 3D core's switch and PLLs, which only the GMU's firmware writes.
 */
#define GMU_STATE_ADDRESS       0x108454

static void
gmu_post_mortem(void)
{
	uint32_t next = rd(gmu.base + GMU_PWR_COL_CP_RESP) & 0xffff, entries = GMU_LOG_SIZE / 16;
	const volatile uint32_t *log = (const volatile uint32_t *)gmu_log.memory;

	to_memory(gmu_log.memory, GMU_LOG_SIZE);
	printf("adreno: %u: the GMU's log (event, time, two values), %u events in, the last 40:\n", step, next);
	for (uint32_t i = next > 40 ? next - 40 : 0; i < next && i + 4 <= entries; i += 4) {
		printf("adreno: %u:   %x %x %x %x | %x %x %x %x | %x %x %x %x | %x %x %x %x\n", step,
		    log[4 * i], log[4 * i + 1], log[4 * i + 2], log[4 * i + 3],
		    log[4 * i + 4], log[4 * i + 5], log[4 * i + 6], log[4 * i + 7],
		    log[4 * i + 8], log[4 * i + 9], log[4 * i + 10], log[4 * i + 11],
		    log[4 * i + 12], log[4 * i + 13], log[4 * i + 14], log[4 * i + 15]);
	}
	for (uint32_t i = 0; i < 24; i += 8) {
		printf("adreno: %u: the GMU's state +%#x: %x %x %x %x %x %x %x %x\n", step, 4 * i,
		    gmu_data(GMU_STATE_ADDRESS + 4 * i), gmu_data(GMU_STATE_ADDRESS + 4 * i + 4),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 8), gmu_data(GMU_STATE_ADDRESS + 4 * i + 12),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 16), gmu_data(GMU_STATE_ADDRESS + 4 * i + 20),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 24), gmu_data(GMU_STATE_ADDRESS + 4 * i + 28));
	}
	rscc_show();
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET);
	get(&gpucc, "gx_domain_misc", GPUCC_GX_DOMAIN_MISC);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 multiplier", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&gpucc, "pll1 multiplier", GPUCC_PLL1_MODE + 4);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
}

/* Send a message whose first word is yet to be made and wait for the GMU's verdict on it. */
static bool
hfi_send(const char *what, uint32_t id, uint32_t *message, uint32_t words)
{
	volatile struct hfi_queue *queue = &hfi->queue[0];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(0));
	uint32_t at = queue->write % HFI_QUEUE_WORDS, number = ++hfi_number & 0xfff, verdict = 0, waiting = 0;
	bool answered = false;

	message[0] = id | words << 8 | number << 20;
	printf("adreno: %u: about to send the GMU %s: message %u, %u words, number %u\n", step, what, id, words, number);
	snprintf(last_write, sizeof(last_write), "step %u sent the GMU message %u (%s)", step, id, what);
	hold(true);
	for (uint32_t i = 0; i < (words + 3) / 4 * 4; i++) {
		data[at] = i < words ? message[i] : 0xfafafafa;
		at = (at + 1) % HFI_QUEUE_WORDS;
	}
	queue->write = at;
	hakios_barrier();
	wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1);
	for (int i = 0; i < 10000 && !answered; i++) {
		sleep_us(100);
		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		if (waiting & 1) {
			wr(gmu.base + GMU_GMU2HOST_INTR_CLR, 1);
			answered = hfi_receive(1, number, &verdict);
		}
		if (rd(gmu.base + GMU_CM3_FW_INIT_RESULT) & GMU_FAILED) {
			break;
		}
	}
	hfi_receive(2, ~0u, &waiting);
	if (!answered || verdict != 0) {
		printf("adreno: %u: the GMU %s (%#x) to %s; fw_init_result %#x, gmu2host_intr_info %#x\n", step,
		    answered ? "says no" : "does not answer", verdict, what, rd(gmu.base + GMU_CM3_FW_INIT_RESULT),
		    rd(gmu.base + GMU_GMU2HOST_INTR_INFO));
		space_faulted(&gmu_space);
		if (!post_mortem_done) {
			post_mortem_done = true;
			gmu_post_mortem();
		}
		return false;
	}
	printf("adreno: %u: the GMU accepts %s\n", step, what);
	return true;
}

/*
 * A vote for a level of a supply: the level, its place in RPMh's list for the rail, and the place
 * of the level the memories' rail must have with it (vendor's setup_volt_dependency_tbl).
 */
static bool
rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *mx, unsigned mx_levels, uint32_t *vote)
{
	unsigned at, with = 0;

	for (at = 0; at < rail_levels && rail[at] < level; at++) {
	}
	if (at == rail_levels || mx_levels == 0) {
		return false;
	}
	while (with + 1 < mx_levels && mx[with] < rail[at]) {
		with++;
	}
	*vote = (uint32_t)rail[at] << 16 | with << 8 | at;
	return true;
}

/* dt: kgsl_3d0_reg_memory: the 3D core's registers; a6xx.xml counts in words */
static struct block gpu = { "gpu", 0, 0x40000 };                        /* soc: adreno { } gpu */
#define GPU_WORD(n)             (4u * (n))
#define RBBM_INT_0_STATUS       GPU_WORD(0x0201)
#define RBBM_STATUS             GPU_WORD(0x0210)
#define RBBM_CLOCK_CNTL         GPU_WORD(0x00ae)
#define CP_RB_BASE              GPU_WORD(0x0800)
#define GMU_CORE_REQUEST        (1u << 30)      /* of host2gmu_intr_set: keep the 3D core up for us; bit 31: no more */
#define GMU_CORE_GRANTED        (1u << 31)      /* of gmu2host_intr_info */

static uint32_t core_khz;               /* the 3D core's speed, as asked of the GMU */

/*
 * What the vendor's driver sends at this point (a6xx_hfi_start; Linux the same with fewer
 * levels): the table of speeds of the 3D core with the supply level each needs -- the phone's
 * three lowest (dt: qcom,gpu-pwrlevels: 315, 450, 550 MHz at "levels" 64, 128, 192) -- and of the
 * GMU itself; the table of bus bandwidth votes, of which Linux gets by with the one for "off"
 * (a6xx_hfi.c: adreno_7c3_build_bw_table); "start"; and the speed wanted now. Then the request
 * to keep the 3D core powered while we use it (a6xx_gmu_oob_set), and its registers can be read.
 */
static bool
step_core_power(void)
{
	const struct adreno_speed *speeds;
	static struct hfi_perf_table perf;
	static struct hfi_bw_table bw;
	uint32_t core_start[2] = { 0, 0 }, start[1] = { 0 }, vote[4] = { 0, 1, 3, HFI_NO_INDEX }, granted = 0, speed = 0;
	uint16_t gfx[16], cx[16], mx[16];
	unsigned gfx_levels, cx_levels, mx_levels;

	if (gpu_profile == NULL) {
		return false;           /* (the driver does not start without one: hakios_adreno_init) */
	}
	speeds = gpu_profile->speeds;

	if (!cx_ready() || !gmu_talks) {
		return false;
	}
	if (!rpmh_resource("gfx.lvl", gfx, &gfx_levels) || !rpmh_resource("cx.lvl", cx, &cx_levels) ||
	    !rpmh_resource("mx.lvl", mx, &mx_levels)) {
		printf("adreno: %u: RPMh's list lacks one of the rails\n", step);
		return false;
	}
	perf.gpu_levels = gpu_profile->speed_count;
	vote[2] = gpu_profile->default_speed;
	for (unsigned i = 0; i < perf.gpu_levels; i++) {
		perf.gpu[i].khz = speeds[i].khz;
		perf.gpu[i].acd = 0xffffffff;           /* no adaptive clocking */
		if (!rail_vote(speeds[i].level, gfx, gfx_levels, mx, mx_levels, &perf.gpu[i].vote)) {
			printf("adreno: %u: RPMh has no level %u for the 3D core's rail\n", step, speeds[i].level);
			return false;
		}
	}
	perf.gmu_levels = 2;
	perf.gmu[1].khz = 200000;
	if (!rail_vote(0, cx, cx_levels, mx, mx_levels, &perf.gmu[0].vote) ||
	    !rail_vote(48, cx, cx_levels, mx, mx_levels, &perf.gmu[1].vote)) {  /* "minimum SVS", the vendor's choice */
		return false;
	}
	printf("adreno: %u: votes: 3D core %#x %#x %#x %#x, GMU %#x %#x\n", step, perf.gpu[0].vote, perf.gpu[1].vote,
	    perf.gpu[2].vote, perf.gpu[3].vote, perf.gmu[0].vote, perf.gmu[1].vote);

	bw.levels = 1;
	bw.ddr_commands = 3;
	bw.ddr_wait = 7;
	bw.ddr_address[0] = rpmh_resource("SH0", NULL, NULL);
	bw.ddr_address[1] = rpmh_resource("MC0", NULL, NULL);
	bw.ddr_address[2] = rpmh_resource("ACV", NULL, NULL);
	bw.ddr_data[0][0] = bw.ddr_data[0][1] = bw.ddr_data[0][2] = 0x40000000;
	bw.cnoc_commands = 1;
	bw.cnoc_wait = 1;
	bw.cnoc_address[0] = rpmh_resource("CN0", NULL, NULL);
	bw.cnoc_data[0][0] = 0x40000000;
	bw.cnoc_data[1][0] = 0x60000001;
	printf("adreno: %u: RPMh's bus resources: SH0 %#x, MC0 %#x, ACV %#x, CN0 %#x (Linux has 0x50004, 0x50000, 0x50088, "
	    "0x5006c)\n", step, bw.ddr_address[0], bw.ddr_address[1], bw.ddr_address[2], bw.cnoc_address[0]);
	if (bw.ddr_address[0] == 0 || bw.ddr_address[1] == 0 || bw.ddr_address[2] == 0 || bw.cnoc_address[0] == 0) {
		return false;
	}

	if (PE_parse_boot_argn("adreno_speed", &speed, sizeof(speed)) && speed >= 1 && speed < perf.gpu_levels) {
		vote[2] = speed;
	}
	core_khz = speeds[vote[2]].khz;
	printf("adreno: %u: the speed wanted: %u MHz\n", step, core_khz / 1000);
	announce("send the GMU its tables (speeds and supply levels, bus votes), \"start\", and the speed wanted; "
	    "from here on it casts votes in RPMh by itself");
	if (!hfi_send("the table of speeds", HFI_PERF_TABLE, &perf.header, sizeof(perf) / 4) ||
	    !hfi_send("the table of bus votes", HFI_BW_TABLE, &bw.header, sizeof(bw) / 4) ||
	    !hfi_send("\"start the core firmware\"", HFI_CORE_FW_START, core_start, 2) ||
	    !hfi_send("the speed wanted", HFI_GX_BW_PERF_VOTE, vote, 4)) {
		return false;
	}

	announce("ask the GMU to power the 3D core and keep it powered");
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
	for (int i = 0; i < 5000 && !(granted & GMU_CORE_GRANTED); i++) {
		sleep_us(100);
		granted = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
	}
	core_is_on = true;                      /* asked for, at least: to be given back */
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	if (!(granted & GMU_CORE_GRANTED) || (rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS) & 0xc0) != 0) {
		printf("adreno: %u: the GMU does not power the 3D core (gmu2host_intr_info %#x, fw_init_result %#x)\n", step,
		    granted, rd(gmu.base + GMU_CM3_FW_INIT_RESULT));
		space_faulted(&gmu_space);
		return false;
	}
	if (!hfi_send("\"start\"", HFI_START, start, 1)) {
		return false;
	}
	printf("adreno: %u: measured: the 3D core's clock runs at %u Hz (%u MHz was asked for), the GMU's in it at %u Hz\n", step,
	    measure_quietly(GPUCC_DEBUG_GX_GFX3D), core_khz / 1000, measure_quietly(GPUCC_DEBUG_GX_GMU));

	announce("read registers of the 3D core itself: the first time it has power");
	get(&gpu, "rbbm_status", RBBM_STATUS);
	get(&gpu, "rbbm_int_0_status", RBBM_INT_0_STATUS);
	get(&gpu, "rbbm_clock_cntl", RBBM_CLOCK_CNTL);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	printf("adreno: %u: THE 3D CORE HAS POWER AND ANSWERS\n", step);
	return !space_faulted(&gmu_space);
}

/* ---- step 18: the 3D core's memory and its microcode -------------------------------------------------------- */

/*
 * The 3D core takes its orders as words in a ring of memory, which a small processor inside it
 * ("SQE", with microcode of its own: a660_sqe.fw) reads up to where a register says we have
 * written. Like the GMU it reaches memory through the SMMU: stream 0, to which this gives
 * context 0, with tables of ours that hold the ring, the microcode and later what is drawn into.
 * What is written to the core's registers before its processor is started, and in what order,
 * is Linux's a6xx_gpu.c hw_init for this GPU, less what only matters once it draws (clock gating,
 * the protection of registers against user programs' commands, counters).
 */
#define CORE_STREAM             0
#define CORE_MATCH              0
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)
#define PTE_READ_ONLY           (1ull << 7)     /* Linux gives the core its microcode so (MSM_BO_GPU_READONLY) */
#define CORE_RING_ADDRESS       0x01000000u
#define CORE_RING_SIZE          0x8000u         /* Linux's; 8192 words */
#define CORE_SQE_ADDRESS        0x01100000u
#define CORE_SCRATCH_ADDRESS    0x01200000u
#define CORE_TARGET_ADDRESS     0x10000000u
#define CORE_NOWHERE            0x7f000000u     /* never given anything */

#define GBIF_QSB_SIDE0          (4 * 0x03)      /* of the bus interface (step 6) */
#define RBBM_GBIF_CLIENT_QOS_CNTL GPU_WORD(0x0011)
#define RBBM_GBIF_HALT          GPU_WORD(0x0016)
#define RBBM_GBIF_HALT_ACK      GPU_WORD(0x0017)
#define RBBM_INTERFACE_HANG_INT_CNTL GPU_WORD(0x001f)
#define RBBM_PERFCTR_CNTL       GPU_WORD(0x0500)
#define RBBM_PERFCTR_GPU_BUSY_MASKED GPU_WORD(0x050b)
#define CP_RB_CNTL              GPU_WORD(0x0802)
#define CP_RB_RPTR              GPU_WORD(0x0806)
#define CP_RB_WPTR              GPU_WORD(0x0807)
#define CP_SQE_CNTL             GPU_WORD(0x0808)
#define CP_HW_FAULT             GPU_WORD(0x0821)
#define CP_INTERRUPT_STATUS     GPU_WORD(0x0823)
#define CP_PROTECT_STATUS       GPU_WORD(0x0824)
#define CP_SQE_INSTR_BASE       GPU_WORD(0x0830)
#define CP_CHICKEN_DBG          GPU_WORD(0x0841)
#define CP_ADDR_MODE_CNTL       GPU_WORD(0x0842)
#define CP_APRIV_CNTL           GPU_WORD(0x0844)
#define CP_ROQ_THRESHOLDS_1     GPU_WORD(0x08c1)
#define CP_ROQ_THRESHOLDS_2     GPU_WORD(0x08c2)
#define CP_MEM_POOL_SIZE        GPU_WORD(0x08c3)
#define CP_AHB_CNTL             GPU_WORD(0x098d)
#define CP_LPAC_PROG_FIFO_SIZE  GPU_WORD(0x0b34)
#define UCHE_WRITE_RANGE_MAX    GPU_WORD(0x0e05)
#define UCHE_WRITE_THRU_BASE    GPU_WORD(0x0e07)
#define UCHE_TRAP_BASE          GPU_WORD(0x0e09)
#define UCHE_CACHE_WAYS         GPU_WORD(0x0e17)
#define UCHE_FILTER_CNTL        GPU_WORD(0x0e18)
#define UCHE_CLIENT_PF          GPU_WORD(0x0e19)
#define RB_DBG_ECO_CNTL         GPU_WORD(0x8e04)
#define PC_DBG_ECO_CNTL         GPU_WORD(0x9e00)
#define RBBM_SECVID_TSB_TRUSTED_BASE GPU_WORD(0xf800)
#define RBBM_SECVID_TSB_TRUSTED_SIZE GPU_WORD(0xf802)
#define RBBM_SECVID_TSB_CNTL    GPU_WORD(0xf803)
#define RBBM_SECVID_TSB_ADDR_MODE_CNTL GPU_WORD(0xf810)
#define CP_RB_CNTL_VALUE        (12u | 2u << 8 | 1u << 27)      /* 2^12 pairs of words; do not copy the read position to memory */

/* commands (Mesa's adreno_pm4.xml); a packet is a header word and so many more */
#define CP_NOP                  0x10
#define CP_WAIT_FOR_IDLE        0x26
#define CP_BLIT                 0x2c
#define CP_MEM_WRITE            0x3d
#define CP_EVENT_WRITE          0x46
#define CP_ME_INIT              0x48
#define CP_SET_MARKER           0x65
#define CP_SET_SECURE_MODE      0x66

/*
 * Linux (qcom_adreno_smmu_write_sctlr): after a fault the core's other requests are served, or it
 * hangs. And the core has a second stream, 1 (dt: gfx3d_lpac; Linux's sc7280.dtsi gives the GPU
 * both): once started, the microcode starts a second command processor ("LPAC"), which fetches
 * its own part of the microcode as that stream at once -- seen on the phone as a request for
 * 0x7e60 into the microcode, refused by an empty context given to stream 1 (adreno_stream1=2).
 * With nothing at all set up for stream 1 the phone resets without a word the moment the
 * command processor is started (adreno_stream1=0); a start with the microcode nowhere
 * (adreno_blind=1) does not get that far.
 */
#define SMMU_SCTLR_SERVE_AFTER_FAULT (1u << 8)
static struct gpu_space core_space = { .name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT };
/* adreno_stream1=2: the second stream gets a context of its own with nothing in it, to see what it asks for */
static struct gpu_space second_space = {
	.name = "the 3D core's second stream", .context = 2, .control = SMMU_SCTLR_SERVE_AFTER_FAULT,
};
#define SECOND_MATCH            2
static bool second_space_is_on, second_stream_is_on;
static struct gpu_block core_ring, core_sqe, core_scratch, core_target;
static bool core_space_is_on, core_runs, zap_is_loaded;
#define RING_WORDS              (CORE_RING_SIZE / 4)
static uint32_t ring_at;                /* where the next word goes: the ring goes round */
static uint32_t ring_sent;              /* up to where the core has been told to read */

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

static void
ring(uint32_t word)
{
	((uint32_t *)core_ring.memory)[ring_at] = word;
	ring_at = (ring_at + 1) % RING_WORDS;
}

/* The header of a command with so many words after it. */
static void
ring_command(uint32_t command, uint32_t words)
{
	ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

/* A register of the 3D core (by its word number) written by command, in the order of the other commands. */
static void
ring_register(uint32_t number, uint32_t value)
{
	ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	ring(value);
}

/* What has been written to the ring since the last time: out to memory, and the core told how far to read. */
static void
ring_send(void)
{
	if (ring_at >= ring_sent) {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (ring_at - ring_sent));
	} else {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (RING_WORDS - ring_sent));
		to_memory(core_ring.memory, 4 * ring_at);
	}
	ring_sent = ring_at;
	wr(gpu.base + CP_RB_WPTR, ring_at);
}

/* Let the 3D core have what is in the ring, and wait until it has taken all of it and rests. */
static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	printf("adreno: %u: about to have the 3D core %s: the ring up to word %u\n", step, what, ring_at);
	snprintf(last_write, sizeof(last_write), "step %u had the 3D core %s", step, what);
	hold(true);
	ring_send();
	for (int i = 0; i < 20000 && (taken != ring_at || (status & ~1u)); i++) {
		sleep_us(100);
		taken = rd(gpu.base + CP_RB_RPTR);
		status = rd(gpu.base + RBBM_STATUS);
	}
	if (taken == ring_at && !(status & ~1u) && rd(gpu.base + CP_HW_FAULT) == 0 && !space_faulted(&core_space)) {
		printf("adreno: %u: the 3D core has done it (ring read up to %u, status %#x)\n", step, taken, status);
		return true;
	}
	printf("adreno: %u: the 3D core does not get through: ring read up to %u of %u, status %#x, interrupts %#x, "
	    "command processor: fault %#x, interrupts %#x, protection %#x\n", step, taken, ring_at, status,
	    rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT), rd(gpu.base + CP_INTERRUPT_STATUS),
	    rd(gpu.base + CP_PROTECT_STATUS));
	space_faulted(&core_space);
	return false;
}

static void
put64(struct block *b, const char *name, uint32_t offset, uint64_t value)
{
	put(b, name, offset, (uint32_t)value);
	put(b, name, offset + 4, (uint32_t)(value >> 32));
}

static bool
step_core_space(void)
{
	const uint8_t *microcode;
	uint64_t size = 0;
	uint32_t stream1 = 1, private = 0;
	uint64_t kernels;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	PE_parse_boot_argn("adreno_stream1", &stream1, sizeof(stream1));
	/*
	 * gpu_private=1: the ring and the page of fences for the core's privileged accesses alone, as Linux maps them
	 * (MSM_BO_MAP_PRIV): CP_APRIV_CNTL makes the ring's own fetches and writes privileged, and a program's command buffer,
	 * run unprivileged, then cannot write into the ring or forge a fence. Off by default until a phone has run with it.
	 */
	PE_parse_boot_argn("gpu_private", &private, sizeof(private));
	kernels = private ? PTE_GMU : PTE_CORE;
	if (private) {
		printf("adreno: gpu_private=1: the ring and the fences are the core's privileged accesses' alone\n");
	}
	announce("make the 3D core's memory: its ring, its microcode (fw/a660_sqe.fw), a page to try writing to");
	microcode = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", "a660_sqe.fw", &size);
	if (microcode == NULL || size < 8 || size > 0x40000 ||
	    !block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, kernels) ||
	    !block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)size - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 4096, kernels)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, microcode + 4, size - 4);       /* the file's first word is not microcode */
	to_memory(core_sqe.memory, core_sqe.size);

	announce("give the SMMU's context 0 these tables and send the 3D core's requests (stream 0) through it");
	core_space_is_on = true;
	if (!space_on(&core_space, CORE_MATCH, CORE_STREAM)) {
		return false;
	}
	if (stream1 == 2) {
		if ((second_space.root = space_new_table(&second_space)) == NULL) {
			return false;
		}
		second_space_is_on = true;
		if (!space_on(&second_space, SECOND_MATCH, 1)) {
			return false;
		}
	} else if (stream1 == 1) {
		second_stream_is_on = true;
		if (!space_stream(&core_space, SECOND_MATCH, 1)) {
			return false;
		}
	}
	get(&gpu, "rbbm_status", RBBM_STATUS);
	return !space_faulted(&core_space);
}

/* ---- step 19: the zap shader, loaded -------------------------------------------------------------------- */

/*
 * The rest of what Linux does with the zap shader (mdt_loader.c: qcom_mdt_pas_init,
 * qcom_mdt_load; adreno_gpu.c: zap_shader_load_mdt): after the header (step 12), TrustZone is
 * told where the image will be -- the two pages the device tree reserves for it
 * (reserved-memory gpu_micro_code@8b71a000, the zap-shader node's memory-region) --, the image's
 * one segment (the file a660_zap.b02, relocatable: at the start of that memory) is put there,
 * and TrustZone is asked to authenticate it and run it. The vendor's driver does this before it
 * starts the 3D core's command processor (a6xx_rb_start: a6xx_microcode_load), Linux after;
 * this phone's own order is kept. Once that is done the memory is TrustZone's, and nothing
 * here can see whether it is so; to write there again would be the end of the run. Our kernels
 * come and go without the phone restarting, so a kernel leaves no zap shader behind: when it
 * gives the GPU back it has TrustZone take the shader away again (gpu_block_stop(); the
 * vendor's driver does the same when it is unloaded: kgsl_zap_shader_unload), and the next one
 * loads it as if the phone had just started. A kernel that did not end in order cannot have
 * done that. So the same request is made here first: TrustZone answers it with success whether
 * it had a shader or not, and hands the memory back cleared (it then reads as zeroes). Should
 * it ever refuse, and then refuse the header or the place too, that is taken to mean that it
 * has a zap shader from before and keeps it: it is used as it is, and nothing is written.
 * (Step 21 is what tells whether the 3D core gets out of secure mode with it.) There was a
 * boot-arg adreno_zap=0 for the second and later runs of a started phone; nothing reads it now.
 */
#define ZAP_MEMORY              0x8b71a000ull
#define ZAP_MEMORY_SIZE         0x2000u

/* TrustZone is to give the zap shader up, and its memory with it. */
static bool
zap_unload(void)
{
	uint64_t answer = ~0ull;

	return scm("to give up the zap shader", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) == 0 &&
	       answer == 0;
}

static bool
step_zap_load(void)
{
	const uint8_t *segment;
	volatile uint8_t *memory;
	uint64_t size = 0, header = 0, answer = ~0ull;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	announce("ask TrustZone to give up a zap shader that a kernel before this one may have left");
	printf("adreno: %u: %s\n", step, zap_unload() ? "TrustZone has given up what it had (it says so with none, too)" :
	    "TRUSTZONE DOES NOT GIVE IT UP: the next answers tell whether it keeps one");
	segment = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", "a660_zap.b02", &size);
	if (segment == NULL || size == 0 || size > 0x1000) {
		return false;
	}
	announce("hand the zap shader's header to TrustZone, tell it where the image goes, put the image there, and ask "
	    "TrustZone to authenticate and run it");
	if (!zap_header(&header)) {
		return false;
	}
	if (scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not take the signature (%#llx)\n", step, answer);
		if (gpu_profile != NULL && gpu_profile->zap_must_authenticate) {
			printf("adreno: %s: authentication not confirmed; GPU startup stops\n", gpu_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		zap_is_loaded = true;
		return true;
	}
	if (scm("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, ZAP_MEMORY, 0x1000,
	    &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not take the place (%#llx)\n", step, answer);
		if (gpu_profile != NULL && gpu_profile->zap_must_authenticate) {
			printf("adreno: %s: zap memory setup not confirmed; GPU startup stops\n", gpu_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		zap_is_loaded = true;
		return true;
	}
	/* (the memory is looked at only now: TrustZone has just said that it is not its own) */
	memory = (volatile uint8_t *)ml_io_map_wcomb(ZAP_MEMORY, ZAP_MEMORY_SIZE);
	printf("adreno: %u: the reserved memory begins %02x %02x %02x %02x, the zap shader %02x %02x %02x %02x\n", step,
	    memory[0], memory[1], memory[2], memory[3], size > 0 ? segment[0] : 0, size > 1 ? segment[1] : 0,
	    size > 2 ? segment[2] : 0, size > 3 ? segment[3] : 0);     /* (a file of fewer than four bytes: not read past) */
	printf("adreno: %u: about to write %llu bytes at %#llx\n", step, size, ZAP_MEMORY);
	snprintf(last_write, sizeof(last_write), "step %u wrote the zap shader into memory at %#llx", step, ZAP_MEMORY);
	hold(true);
	for (uint64_t i = 0; i < 0x1000; i++) {
		memory[i] = i < size ? segment[i] : 0;
	}
	hakios_barrier();
	if (scm("to authenticate the zap shader and run it", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_GPU, 0,
	    0, &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not authenticate the zap shader (%#llx)\n", step, answer);
		return false;
	}
	printf("adreno: %u: TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\n", step);
	zap_is_loaded = true;
	return true;
}

/* ---- step 20: the 3D core's registers, its command processor started, its first command ------------------- */

static bool
step_core_start(void)
{
	static const uint32_t address_modes[] = { 0x0842, 0x0c01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601, 0x9601, 0x0e00, 0xae01,
		                                  0xb601, 0xf810 };
	uint32_t blind = 0;

	if (!cx_ready() || !core_is_on || !core_space_is_on) {
		return false;
	}
	announce("write the 3D core's registers as Linux does before it starts the command processor: the first writes "
	    "to the core itself");
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gpu, "rbbm_gbif_halt", RBBM_GBIF_HALT, 0);
	put(&gpu, "rbbm_secvid_tsb_cntl", RBBM_SECVID_TSB_CNTL, 0);
	put64(&gpu, "rbbm_secvid_tsb_trusted_base", RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	put(&gpu, "rbbm_secvid_tsb_trusted_size", RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	for (unsigned i = 0; i < sizeof(address_modes) / sizeof(address_modes[0]); i++) {
		put(&gpu, "address mode: 64 bits", GPU_WORD(address_modes[i]), 1);
	}
	for (unsigned i = 0; i < 4; i++) {
		put(&gbif, "qsb_side", GBIF_QSB_SIDE0 + 4 * i, 0x00071620);
	}
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 3);
	put(&gpu, "rbbm_perfctr_gpu_busy_masked", RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	put64(&gpu, "uche_write_range_max", UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ull);
	put64(&gpu, "uche_trap_base", UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_write_thru_base", UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put(&gpu, "uche_filter_cntl", UCHE_FILTER_CNTL, 0x804);
	put(&gpu, "uche_cache_ways", UCHE_CACHE_WAYS, 0x4);
	put(&gpu, "cp_roq_thresholds_2", CP_ROQ_THRESHOLDS_2, 0x02000140);
	put(&gpu, "cp_roq_thresholds_1", CP_ROQ_THRESHOLDS_1, 0x8040362c);
	put(&gpu, "cp_lpac_prog_fifo_size", CP_LPAC_PROG_FIFO_SIZE, 0x20);
	put(&gpu, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 128);
	put(&gpu, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, (gpu_profile ? gpu_profile->primitive_fifo : 0x00200000) | 0x200);
	put(&gpu, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	/*
	 * How textures in the GPU's own tiled and compressed layouts are laid out in memory (Linux's
	 * a6xx_calc_ubwc_config, a6xx_set_ubwc_config for this GPU: highest bank bit 14, and the
	 * rest as below); Mesa is told the same (hakios_gpu_parameter()).
	 */
	/*
	 * Bit 4 is AMSBC: vendor kgsl (adreno_a6xx.c, the NC mode write) sets it only for UBWC 3.0, "only valid for A640 and A680". The
	 * display decodes UBWC 2.0 (fb_ubwc=1, iokit/fb_ubwc.h), so the compressed screen writes without it. Bit 12 is clear, so level 2 swizzling
	 * is on: that is the swizzle the display's UBWC_STATIC_CTRL has to match (fb_ubwc_swizzle), not bit 4.
	 */
	uint32_t ubwcScreen = 0;

	PE_parse_boot_argn("fb_ubwc", &ubwcScreen, sizeof(ubwcScreen));
	put(&gpu, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | (ubwcScreen ? 0 : 1u << 4) | 1u << 1);
	put(&gpu, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 1u << 1);
	put(&gpu, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 1u << 1);
	put(&gpu, "uche_mode_cntl", GPU_WORD(0x0e01), 1u << 21);
	put(&gpu, "rbbm_nc_mode_cntl", GPU_WORD(0x0534), 1);
	put(&gpu, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	put(&gpu, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | (gpu_profile ? gpu_profile->hang_cycles : 0x1fffff));
	put(&gpu, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	/* a6xx_start: A642 uses the A660 dual queue / almost-full configuration. */
	if (gpu_profile != NULL && gpu_profile->uche_cmdq_config != 0) {
		put(&gpu, "uche_cmdq_config", GPU_WORD(0x0e3c), gpu_profile->uche_cmdq_config);
	}
	put(&gpu, "cp_chicken_dbg", CP_CHICKEN_DBG, 1);
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0);
	put(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL, 1u << 6 | 1u << 5 | 1u << 3 | 1u << 2 | 1u << 1);
	put(&gpu, "rb_dbg_eco_cntl", RB_DBG_ECO_CNTL, 0x04100000);     /* Mesa's value for this GPU */
	/*
	 * adreno_blind=1: the command processor is started with its microcode at an address where
	 * nothing is. All it can do then is ask the SMMU for it, and the SMMU's record of the refusal
	 * shows that its requests come through context 0 as meant, and what they look like.
	 */
	PE_parse_boot_argn("adreno_blind", &blind, sizeof(blind));
	put64(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE, blind ? CORE_NOWHERE : CORE_SQE_ADDRESS);
	put64(&gpu, "cp_rb_base", CP_RB_BASE, CORE_RING_ADDRESS);
	put(&gpu, "cp_rb_cntl", CP_RB_CNTL, CP_RB_CNTL_VALUE);
	get(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	get(&gpu, "cp_rb_cntl", CP_RB_CNTL);
	get(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL);
	get(&gpu, "rbbm_status", RBBM_STATUS);

	announce(blind ? "start the 3D core's command processor with its microcode nowhere" :
	    "start the 3D core's command processor");
	core_runs = true;
	put(&gpu, "cp_sqe_cntl", CP_SQE_CNTL, 1);
	sleep_ms(20);
	printf("adreno: %u: alive after it; status %#x, interrupts %#x, command processor: fault %#x, interrupts %#x, "
	    "protection %#x, ring read up to %u\n", step, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
	    rd(gpu.base + CP_HW_FAULT), rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS),
	    rd(gpu.base + CP_RB_RPTR));
	get(&smmu, "sgfsr", SMMU_SGFSR);
	get(&smmu, "sgfsynr0", SMMU_SGFSR + 8);
	get(&smmu, "sgfsynr1", SMMU_SGFSR + 12);
	if (blind) {
		return space_faulted(&core_space);
	}
	if (second_space_is_on) {
		sleep_ms(200);
		return space_faulted(&second_space) | !space_faulted(&core_space);
	}
	if (space_faulted(&core_space)) {
		return false;
	}

	announce("give the 3D core its first command, \"initialize\"");
	ring_command(CP_ME_INIT, 8);            /* a6xx_cp_init */
	ring(0x0000002f);
	ring(0x00000003);                       /* several hardware contexts */
	ring(0x20000000);                       /* error detection */
	ring(0);
	ring(0);
	ring(0);
	ring(0);
	ring(0);
	if (!ring_run("initialize its command processor")) {
		return false;
	}
	printf("adreno: %u: THE 3D CORE TAKES COMMANDS\n", step);
	return true;
}

/* ---- step 21: out of secure mode; a word written on command ------------------------------------------------ */

static bool
step_core_commands(void)
{
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.memory;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	announce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!ring_run("leave secure mode")) {
		return false;
	}
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS);
	ring(0);
	ring(0x600dc0de);
	if (!ring_run("write a word to memory")) {
		return false;
	}
	to_memory(core_scratch.memory, 64);
	printf("adreno: %u: the page reads %#x: %s\n", step, scratch[0], scratch[0] == 0x600dc0de ?
	    "THE 3D CORE WRITES OUR MEMORY ON COMMAND" : "not what it was told to write");
	return scratch[0] == 0x600dc0de;
}

/* ---- step 22: a frame filled by the GPU, on the panel ------------------------------------------------------ */

/*
 * The simplest thing the 3D core draws: its 2D engine filling a rectangle with one colour (Mesa's
 * fd6_blitter.cc: fd6_clear_surface; the registers under their older names, as in Linux's
 * a6xx.xml), three times for three bands. The picture is 32-bit pixels in rows of a multiple of
 * 64 bytes, in memory of ours; the framebuffer driver copies it to the panel.
 */
#define RB_CCU_CNTL             0x8e07          /* register numbers: these are written by command */
#define GRAS_2D_BLIT_CNTL       0x8400
#define GRAS_2D_DST_TL          0x8405
#define GRAS_2D_DST_BR          0x8406
#define RB_2D_BLIT_CNTL         0x8c00
#define RB_2D_PIXEL_CNTL        0x8c01
#define RB_2D_DST_INFO          0x8c17
#define RB_2D_DST               0x8c18
#define RB_2D_DST_PITCH         0x8c1a
#define RB_2D_SRC_SOLID_C0      0x8c2c
#define SP_2D_DST_FORMAT        0xacc0
#define FORMAT_8888             0x30
#define BLIT_SOLID_8888         (1u << 7 | FORMAT_8888 << 8 | 0xfu << 20 | 0x10u << 24) /* one colour; all channels; 8-bit */
#define DST_BGRA_LINEAR         (FORMAT_8888 | 1u << 10)        /* rows of pixels, blue first in memory */
#define EVENT_FLUSH_COLOR       0x1d
#define EVENT_CACHE_FLUSH       0x04
#define TARGET_WIDTH            1080
#define TARGET_HEIGHT           2400
#define TARGET_ROW              4352            /* 1088 pixels: the next multiple of 64 bytes */

extern void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t row_bytes);

static void
ring_fill(uint32_t top, uint32_t bottom, uint32_t red, uint32_t green, uint32_t blue)
{
	ring_register(GRAS_2D_DST_TL, top << 16);
	ring_register(GRAS_2D_DST_BR, (TARGET_WIDTH - 1) | (bottom - 1) << 16);
	ring_register(RB_2D_SRC_SOLID_C0, red);         /* a register for each part of the colour, 0 to 255 */
	ring_register(RB_2D_SRC_SOLID_C0 + 1, green);
	ring_register(RB_2D_SRC_SOLID_C0 + 2, blue);
	ring_register(RB_2D_SRC_SOLID_C0 + 3, 255);
	ring_register(RB_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(GRAS_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(SP_2D_DST_FORMAT, 1 | FORMAT_8888 << 3 | 0xfu << 12);
	ring_register(RB_2D_PIXEL_CNTL, 0);
	ring_register(RB_2D_DST_INFO, DST_BGRA_LINEAR);
	ring_register(RB_2D_DST, CORE_TARGET_ADDRESS);
	ring_register(RB_2D_DST + 1, 0);
	ring_register(RB_2D_DST_PITCH, TARGET_ROW >> 6);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(CP_BLIT, 1);
	ring(3);                                /* "scale": the 2D engine's one operation */
}

static bool
step_frame(void)
{
	const volatile uint8_t *pixel;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	announce("make a picture's worth of memory for the 3D core (10 MB) and have it fill three bands of colour");
	if (!block_new(&core_space, &core_target, CORE_TARGET_ADDRESS, TARGET_ROW * TARGET_HEIGHT, PTE_CORE)) {
		return false;
	}
	/* tables that the SMMU has in use have grown: it has not seen these addresses, so nothing stale to forget */
	for (uint32_t i = 0; i < core_space.table_count; i++) {
		to_memory((vm_offset_t)core_space.tables[i].table, 4096);
	}
	ring_command(CP_SET_MARKER, 1);
	ring(12);                               /* "2D blits follow" */
	ring_register(RB_CCU_CNTL, 0x10000004); /* Mesa's for this GPU when it draws straight into memory */
	ring_fill(0, 800, 255, 128, 0);         /* orange */
	ring_fill(800, 1600, 255, 255, 255);
	ring_fill(1600, TARGET_HEIGHT, 0, 128, 255);
	/*
	 * What it has drawn out of its caches into memory. Each of the two events is followed by an
	 * address and a word that the core writes there when it is done (Linux's a6xx_submit; Mesa's
	 * tu6_emit_event_write: the events named ..._TS): the core takes those three words whether
	 * they are there or not.
	 */
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_FLUSH_COLOR);
	ring(CORE_SCRATCH_ADDRESS + 32);
	ring(0);
	ring(0x0c0c0c0c);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_FLUSH);
	ring(CORE_SCRATCH_ADDRESS + 16);
	ring(0);
	ring(0x0d0e0d0e);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("fill a picture")) {
		return false;
	}
	to_memory(core_scratch.memory, 64);
	printf("adreno: %u: the words it writes when its caches are in memory: %#x, %#x (told: 0xc0c0c0c, 0xd0e0d0e)\n", step,
	    ((volatile uint32_t *)core_scratch.memory)[8], ((volatile uint32_t *)core_scratch.memory)[4]);
	to_memory(core_target.memory, core_target.size);
	pixel = (const volatile uint8_t *)core_target.memory;
	printf("adreno: %u: the picture's first pixel is %02x %02x %02x %02x (blue green red alpha; told: 00 80 ff ff), one in "
	    "the middle %02x %02x %02x %02x, one in the last row %02x %02x %02x %02x\n", step, pixel[0], pixel[1], pixel[2],
	    pixel[3], pixel[1200 * TARGET_ROW + 2160], pixel[1200 * TARGET_ROW + 2161], pixel[1200 * TARGET_ROW + 2162],
	    pixel[1200 * TARGET_ROW + 2163], pixel[2399 * TARGET_ROW + 4316], pixel[2399 * TARGET_ROW + 4317],
	    pixel[2399 * TARGET_ROW + 4318], pixel[2399 * TARGET_ROW + 4319]);
	if ((pixel[0] | pixel[1] | pixel[2]) == 0 || pixel[1200 * TARGET_ROW + 2160] == 0 || (pixel[2399 * TARGET_ROW + 4316] |
	    pixel[2399 * TARGET_ROW + 4317] | pixel[2399 * TARGET_ROW + 4318]) == 0) {
		printf("adreno: %u: the picture is not what the 3D core was told to draw\n", step);
		return false;
	}
	MiniIOMobileFramebufferShow((const uint8_t *)core_target.memory, TARGET_WIDTH, TARGET_HEIGHT, TARGET_ROW);
	printf("adreno: %u: A PICTURE DRAWN BY THE GPU IS ON THE PANEL: orange, white, blue from the top\n", step);
	return true;
}

/* ---- the way back ------------------------------------------------------------------------------------- */

/*
 * Nothing of the GPU block may outlive the kernel that started it: the memory its SMMU context
 * points into is the next kernel's to use. In the order of Linux's a6xx_gmu_shutdown: the 3D
 * core given back, the GMU told to drop its votes ("slumber") and stopped, its RPMh channel put
 * to sleep; then the processor into reset and its stream sent nowhere.
 */
/*
 * The 3D core's own power switch is the GMU's to operate. Where the GMU is gone and has left it
 * on (it is in reset; it did not answer when told to slumber), the switch is turned off from
 * here (vendor's a6xx_gmu_suspend): a core that keeps its power while the rest of the block
 * loses it is found by the next start as the last one left it, in the middle of things.
 */
static void
gx_off(void)
{
	uint32_t gx = get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);

	if (gx & GDSC_POWER_ON) {
		put(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR, gx | GDSC_SW_COLLAPSE);
		wait_for(&gpucc, GPUCC_GX_GDSCR, GDSC_POWER_ON, 0, 100);
		get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	}
}

/* What step 4 does when it finds the GPU block running: see there. Nothing here has been set up by this kernel. */
/* A clock of the GPU block running: its control register says on, and the clock is not said to be off */
static bool
gpucc_running(uint32_t cbcr)
{
	return (rd(gpucc.base + cbcr) & (CBCR_ENABLE | CBCR_OFF)) == CBCR_ENABLE;
}

/* The register bus's clock, whose control register says nothing on this phone: measured, as cx_ready() does */
static bool
ahb_running(void)
{
	uint32_t hz = measure_quietly(GPUCC_DEBUG_AHB);

	return hz != MEASURE_FAILED && hz >= 1000000;
}

static void
stale_stop(void)
{
	/*
	 * (the GMU, the RSCC and the SMMU are written only while their clocks run: a kernel that stopped before its step 5,
	 * or failed in it, leaves CX on with them off -- and a register of a block whose clock is off hangs the bus. Then CX
	 * alone is switched off: a GMU without its clock does not run anyway.)
	 */
	if (!gpucc_running(GPUCC_CX_GMU_CBCR) || !gpucc_running(GPUCC_HUB_AON_CBCR) || !ahb_running()) {
		printf("adreno: %u: the GMU's clocks are off: the GMU, the RSCC and the SMMU are not touched, CX alone switched off\n",
		    step);
		put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
		for (int i = 0; i < 1000 && cx_is_on(); i++) {
			sleep_us(100);
		}
		get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
		return;
	}
	need(&gmu);
	need(&rscc);
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	gx_off();
	if (rd(rscc.base + RSCC_SEQ_MEM_0_DRV0) == 0xeaaae5a0 && !(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	if (smmu_layout()) {
		for (uint32_t match = 0; match < 3; match++) {
			put(&smmu, "smr", SMMU_SMR(match), 0);
			put(&smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
			put(&smmu, "cb sctlr", (smmu_pages + match) * smmu_page + SMMU_CB_SCTLR, 0);
		}
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 && cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
}

/*
 * The GPU block's bus interface is told to let what is under way finish and to start nothing
 * more (Linux's a6xx_bus_clear_pending_transactions). (Without it, a core whose SMMU context is
 * taken away under a draw leaves the SMMU waiting for good, and the CX half cannot be switched
 * off any more: only a restart of the phone gets the GPU back.)
 * `for_good`: the 3D core may be in the middle of a frame and nobody will tell it to stop (a
 * panic; a core that does not come to rest): its own side is halted too, and all of it stays
 * halted, so that nothing of it reaches memory after this, whatever becomes of its tables.
 * Otherwise the halt is lifted again at once, as Linux does: the GMU reaches its memory through
 * the same interface, and one that cannot read its messages does not answer "slumber".
 */
static bool
core_bus_halt(bool for_good)
{
	bool acknowledged = true;

	/* (each acknowledgement waited for 100 ms at most, by the clock -- also with interrupts off, on a run's way back) */
	if (for_good) {
		wr(gpu.base + RBBM_GBIF_HALT, 1);
		for (int i = 0; i < 10000 && !(rd(gpu.base + RBBM_GBIF_HALT_ACK) & 1); i++) {
			spin_us(10);
		}
		acknowledged &= (rd(gpu.base + RBBM_GBIF_HALT_ACK) & 1) != 0;
	}
	wr(gbif.base + GBIF_HALT, 1);
	for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 1); i++) {
		spin_us(10);
	}
	wr(gbif.base + GBIF_HALT, 2);
	for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 2); i++) {
		spin_us(10);
	}
	acknowledged &= (rd(gbif.base + GBIF_HALT_ACK) & 3) == 3;
	if (!for_good) {
		wr(gbif.base + GBIF_HALT, 0);
	}
	return acknowledged;
}

static bool core_stuck;                 /* the 3D core has not finished what it was given, and is not waited for */

static void
gpu_block_stop(void)
{
	uint32_t slumber[3] = { 0, 0, 0 };
	bool power_off = cx_ours;               /* (also where a step failed before the GMU had its memory: steps 5 to 12) */

	step = 0;
	newest_step = ~0u;
	if (core_runs && core_is_on) {
		/* (what the core looks like when it is given back: a GMU that then does not answer may have its reasons here) */
		printf("adreno: %u: the 3D core before it is stopped: status %#x, interrupts %#x, ring read up to %u of %u; the GMU "
		    "sees it busy: %#x\n", step, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
		    rd(gpu.base + CP_RB_RPTR), ring_at, rd(gmu.base + GMU_AO_GPU_CX_BUSY_STATUS));
		core_bus_halt(core_stuck);
		printf("adreno: %u: the GPU block's bus has been halted%s (rbbm_gbif_halt_ack %#x, gbif halt_ack %#x)\n", step,
		    core_stuck ? ", the 3D core's side too, and stays so" : " and let go again", rd(gpu.base + RBBM_GBIF_HALT_ACK),
		    rd(gbif.base + GBIF_HALT_ACK));
	}
	if (core_is_on) {
		put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, 1u << 31);
		core_is_on = false;
	}
	if (gmu_talks) {
		hfi_send("\"slumber\"", HFI_PREPARE_SLUMBER, slumber, 3);
		if (!wait_for(&gmu, GMU_AO_GPU_CX_BUSY_STATUS, 1u << 23, 0, 100)) {
			get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
		}
		get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
		get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
		gmu_talks = false;
	}
	if (gmu_runs) {
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
		gx_off();                               /* (a GMU that has slumbered has done it itself) */
		core_runs = false;                      /* (no register of the 3D core is to be reached from here on) */
	}
	if (zap_is_loaded) {
		/* the next kernel loads its own: see step_zap_load() */
		printf("adreno: %u: the zap shader: %s\n", step, zap_unload() ? "TrustZone has given it up" :
		    "TRUSTZONE DOES NOT GIVE IT UP; the next kernel will find it there");
		zap_is_loaded = false;
	}
	/* vendor's a6xx_rscc_sleep_sequence: the GMU's votes in RPMh are dropped, by the always-on sequencer */
	if (rsc_awake && rd(rscc.base + RSCC_SEQ_MEM_0_DRV0) == 0xeaaae5a0) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		if (!wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100)) {
			printf("adreno: %u: the GMU's RPMh channel does not go to sleep\n", step);
		}
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	rsc_awake = false;
	if (gmu_space_is_on) {
		space_faulted(&gmu_space);
		space_off(&gmu_space, GMU_MATCH);
		gmu_space_is_on = false;
		power_off = true;
	}
	if (second_space_is_on) {
		space_faulted(&second_space);
		space_off(&second_space, SECOND_MATCH);
		second_space_is_on = false;
	}
	if (second_stream_is_on) {
		put(&smmu, "smr", SMMU_SMR(SECOND_MATCH), 0);
		put(&smmu, "s2cr", SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		second_stream_is_on = false;
	}
	if (core_space_is_on) {
		space_faulted(&core_space);
		space_off(&core_space, CORE_MATCH);
		core_space_is_on = core_runs = false;
	}
	/*
	 * And the CX half off again, as it was when the phone started: the GMU with all it remembers
	 * and the SMMU lose their power, and the next time starts from nothing (vendor's
	 * a6xx_gmu_suspend). The switch takes votes; ours is all this withdraws.
	 */
	if (power_off && gpucc_answers()) {
		put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
		for (int i = 0; i < 1000 && cx_is_on(); i++) {
			sleep_us(100);
		}
		get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
		get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
		cx_off = !cx_is_on();
		cx_ours = false;
	}
	/* (and what step 5 turned on in the global controller, once nothing of the GPU's runs: as the phone's start leaves it) */
	if (cx_off) {
		if (gcc_ours.ddrss) {
			put(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, rd(gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.snoc) {
			put(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, rd(gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.memnoc) {
			put(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, rd(gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.pll_vote) {
			put(&gcc, "pll votes", GCC_PLL_VOTE, rd(gcc.base + GCC_PLL_VOTE) & ~GCC_PLL_VOTE_GPU_DIV);
		}
		bzero(&gcc_ours, sizeof(gcc_ours));
	}
}

/*
 * The same when there is no time for asking: the kernel is on its way back to the loader (the
 * end of a run, a panic). Only the two writes that keep the GMU out of memory that is no longer
 * its to use.
 */
void hakios_display_scanout_quiesce(void);

void
hakios_adreno_quiesce(void)
{
	hakios_display_scanout_quiesce();      /* the display fetches the loader's framebuffer again, if a surface of ours was shown */
	if (gpu_is_a618()) {
		a618_adreno_quiesce();
		return;
	}
	if (cx_off) {
		return;
	}
	if (gmu_runs) {
		wr(gmu.base + GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
	}
	if (core_runs) {
		/*
		 * (only while the 3D core has its power: a stop that a panic cut short after gx_off() leaves core_runs set, and a
		 * register of a block whose power is off hangs the bus)
		 */
		if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
			core_bus_halt(true);
		}
		core_runs = false;
	}
	/*
	 * (each stream's match taken away and its stream sent to fault, as space_off() does: a context with its SCTLR alone
	 * cleared is one whose translation is skipped, and what the core or the GMU still writes would go to the physical
	 * memory its addresses name -- somebody else's after the run)
	 */
	if (gmu_space_is_on) {
		wr(smmu.base + SMMU_SMR(GMU_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(GMU_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&gmu_space) + SMMU_CB_SCTLR, 0);
		gmu_space_is_on = false;
	}
	/* (the core's second stream goes through context 0 too: sent to fault before that context stops translating) */
	if (second_stream_is_on) {
		wr(smmu.base + SMMU_SMR(SECOND_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		second_stream_is_on = false;
	}
	if (core_space_is_on) {
		wr(smmu.base + SMMU_SMR(CORE_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(CORE_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&core_space) + SMMU_CB_SCTLR, 0);
		core_space_is_on = false;
	}
	if (second_space_is_on) {
		wr(smmu.base + SMMU_SMR(SECOND_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&second_space) + SMMU_CB_SCTLR, 0);
		second_space_is_on = false;
	}
}

/* ---- the GPU kept on, for the system to draw with --------------------------------------------------- */

/*
 * With boot-arg adreno_keep=1 the steps are not undone: the GPU block stays as step 21 leaves it,
 * the 3D core powered and taking commands, and the service HakiosGPU (iokit/Kernel/BoardGPU.cpp)
 * hands it to programs through the interface of Linux's msm driver, which is what Mesa's
 * freedreno speaks. That file keeps the buffers and the clients; what is the GPU's is here:
 * addresses in the 3D core's SMMU context, the ring, and the word by which the core says how
 * far it has got (a "fence": a submission's number, written by the core when it is through
 * with it). The caller holds one lock around all of these.
 *
 * Boot-arg gpu_recover=1: a submission the core never finishes does not cost the rest of the
 * run. The core's own half is reset and started again, and what was outstanding is given up
 * (hakios_gpu_recover() below, which says what is done and which source says so). Without it
 * such a submission is only reported, and the GPU stays stopped.
 */
#define GPU_CHIP_ID             (gpu_profile ? (uint64_t)gpu_profile->chip_id : 0x06030500ull)
#define GPU_ADDRESSES_START     0x20000000ull   /* above everything the steps use; below 4 GB, as Linux keeps them */
#define GPU_ADDRESSES_SIZE      0xe0000000ull
#define GPU_FENCE_AT            0x40            /* in the scratch page */
#define GPU_TIMES_AT            0x400           /* ... and when the core began and ended each of its last submissions */
#define GPU_TIMES               64
#define CP_ALWAYS_ON_COUNTER    0x0980          /* ticks of the 19.2 MHz crystal, 64 bits: for the core to read itself */
#define CP_REG_TO_MEM           0x3e
#define CP_SCRATCH_REG2         0x0885
#define CP_IB1_BASE             GPU_WORD(0x0928)
#define CP_IB1_REM_SIZE         GPU_WORD(0x092a)
#define CP_IB2_BASE             GPU_WORD(0x092b)
#define CP_IB2_REM_SIZE         GPU_WORD(0x092d)
#define CP_INDIRECT_BUFFER      0x3f
#define EVENT_INVALIDATE_DEPTH  0x18
#define EVENT_INVALIDATE_COLOR  0x19
/* and, for a core that has stopped answering (gpu_recover=1: hakios_gpu_recover() below) */
#define RBBM_SW_RESET_CMD       GPU_WORD(0x0043)        /* a6xx.xml; 1 holds the 3D core's own half (GX) in reset */
#define RBBM_INT_CLEAR_CMD      GPU_WORD(0x0037)        /* the bits of rbbm_int_0_status written here are forgotten */
#define GMU_PWR_COL_KEEPALIVE   GMU_WORD(0x50c3)        /* a6xx_gmu.xml; 1: the GMU keeps the core powered, whatever it makes of it */
#define GMU_AHB_FENCE_STATUS_CLR GMU_WORD(0x9314)       /* the bits of ahb_fence_status written here are forgotten */
#define GPU_RECOVERIES          64                      /* at most in one run: a program that hangs every submission fills no log with this */

static bool gpu_kept;
static uint32_t gpu_fence;              /* the number of the last submission */
static uint32_t gpu_timed;              /* ... of the last whose times have been added up */
static uint64_t gpu_ticks;              /* how long the core has worked on the submissions added up */
static uint32_t gpu_timed_count;
static uint32_t gpu_timed_by[7];        /* ... how many of them under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
static uint32_t gpu_exact = 1;          /* boot-arg gpu_exact=0: the core does not wait to be idle before it notes the time */
static uint32_t gpu_recover;            /* boot-arg gpu_recover=1: a core that has stopped answering is reset and given work again */
static uint32_t gpu_recoveries;         /* ... and how many times that has been done in this run */
uint32_t gpu_log;                       /* boot-arg gpu_log=1: a line for every submission and the time the core spent on it */
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
static struct {
	uint64_t start, size;
} gpu_free[1024];                       /* the addresses not in use, in order */
static unsigned gpu_free_count;

/*
 * ---- the 3D core's addresses, and who owns them -------------------------------------------
 *
 * There is one address space for everything the 3D core reads and writes: context 0 of the
 * GPU's SMMU, 39 bits of it, three levels of 4K pages, made by step 18 (core_space above).
 * Below GPU_ADDRESSES_START the steps put their own blocks at constants of their own -- the
 * ring at 0x01000000, the microcode at 0x01100000, the scratch page at 0x01200000, the test's
 * target at 0x10000000 -- and those are constants and not allocations: there is one of each
 * for the whole run. From GPU_ADDRESSES_START up the addresses are handed out a buffer at a
 * time by hakios_gpu_address() out of gpu_free, which is this driver's whole allocator: a
 * list of what is not in use, lowest first, first fit, coalesced when given back.
 *
 * That division of labour is Linux's msm, not an invention here. There the kernel picks an
 * address out of a drm_mm when a buffer is first asked about and keeps it in the object until
 * the object goes (msm_gem_get_iova -> get_vma_locked), and userspace only asks:
 * MSM_INFO_GET_IOVA. Mesa's freedreno does exactly that and nothing else -- fd_bo_init_common
 * sets bo->iova from msm_bo_iova(), one GEM_INFO call per buffer -- so the kernel is the
 * allocator for both of this port's consumers and neither of them fights it.
 *
 * One thing to know before anything is built on these addresses: there is one space, so an
 * address is the same memory in every program. That is what makes an argument buffer possible
 * at all -- a buffer of addresses means something wherever it is read -- and it is also why
 * one program's shader can reach another's buffers by naming an address it was never given.
 * Nothing here can check an address a shader computes; only page tables of the client's own
 * could, and there is one context for everybody (space_on() above, context 0).
 *
 * boot-arg gpu_va:
 *   0 (the default)  as it has always been. Addresses packed one allocation after another,
 *                    and VA_START/VA_SIZE not answered.
 *   1                VA_START and VA_SIZE answered, and the space's state printed with the
 *                    other GPU numbers. Not one address changes.
 *   2               ... and a granule of addresses left unmapped after every buffer, so that a
 *                    read or a write that runs off the end of one buffer falls into nothing and
 *                    the SMMU says so with the address (space_faulted()) instead of landing
 *                    silently in whatever buffer was made next. This is for argument buffers
 *                    above all: there the GPU dereferences an address that a program wrote into
 *                    memory, and a wrong address is otherwise indistinguishable from wrong data.
 *                    Every address moves, so it is not the default.
 *
 * Why VA_START and VA_SIZE are behind the arg rather than always answered: in msm they mean
 * "this space is yours to place buffers in", and msm refuses them outright to a client that
 * does not have page tables of its own (adreno_gpu.c, adreno_get_param: -EINVAL when
 * ctx->aspace == gpu->aspace). Here every client is in the one context 0, so the honest
 * default is msm's refusal; with the arg they are answered as what they are here, which is
 * the range the kernel allocates out of -- a number to size a heap or maxBufferLength against,
 * not a licence to place anything. Nothing in Mesa is affected either way: freedreno asks
 * VA_SIZE only at drm version 9 and up (FD_VERSION_VA_SIZE), and components/metal/tools/mesa/darwin-drm says 1.7.
 */
uint32_t gpu_va;                        /* boot-arg gpu_va: 0 as before, 1 describe, 2 also guard */
#define GPU_ADDRESS_GRANULE     0x10000ull      /* what one allocation is rounded up to */
static uint64_t gpu_va_used;            /* addresses handed out and not given back */
static uint32_t gpu_va_live;            /* ... to how many buffers */
static unsigned gpu_va_holes;           /* the most entries of gpu_free ever in use at once */
static uint64_t gpu_va_lost;            /* given back, and gpu_free had no room to remember it */
static uint32_t gpu_va_refused;         /* allocations that found no run long enough */

/*
 * How many addresses a buffer of so many bytes takes. Both ends of the allocator use this, so
 * the guard is part of the allocation and not a hole left between two: a buffer given back
 * returns its guard with it and the free list coalesces exactly as it did without the arg.
 * A hole per live buffer would instead fill the 1024 entries and start losing addresses.
 */
static uint64_t
gpu_address_span(uint64_t size)
{
	uint64_t span = (size + (GPU_ADDRESS_GRANULE - 1)) & ~(GPU_ADDRESS_GRANULE - 1);

	return gpu_va >= 2 ? span + GPU_ADDRESS_GRANULE : span;
}

extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);       /* takes the clients' lock, then calls hakios_gpu_stop() */
static void gpu_block_stop(void);

/*
 * A run that ends in order -- its time is up, the host asks for the end, five fingers on the
 * screen, a halt: whoever is about to call loader_return() for one of these calls
 * hakios_adreno_stop() first, from a thread that may wait -- gives the GPU back as the steps'
 * own ending does, and the next kernel finds the GPU block as the phone's start leaves it. A
 * panic cannot: it leaves the GPU block running but quiet (hakios_adreno_quiesce()), and the
 * next kernel's step 4 takes it down (stale_stop()). Boot-arg adreno_dirty=1 makes every ending
 * a panic's in this respect, to see that work.
 */
void
hakios_gpu_stop(void)
{
	if (gpu_is_a618()) {
		a618_gpu_stop();
		return;
	}
	if (gpu_kept) {
		uint32_t waited = 0;

		gpu_kept = false;                       /* (nothing more is taken) */
		quiet = false;
		/*
		 * What the core has been given, it finishes first: told to slumber in the middle of a
		 * frame, the GMU may not answer. Half a second at the most; then its bus is halted
		 * for good, and its power switched off from here.
		 */
		while (!hakios_gpu_done(gpu_fence) && waited < 5000) {
			sleep_us(100);
			waited++;
		}
		core_stuck = !hakios_gpu_done(gpu_fence);
		printf("adreno: the run is about to end: the GPU is given back (%s after %u us)\n",
		    core_stuck ? "STILL AT WORK" : "it had finished what it was given", 100 * waited);
		gpu_block_stop();
	}
}

void
hakios_adreno_stop(void)
{
	if (gpu_is_a618()) {
		a618_adreno_stop();
		return;
	}
	uint32_t dirty = 0;

	if (gpu_kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty)) {
		HakiosGPUStop();
	}
}

bool
hakios_gpu_ready(void)
{
	if (gpu_is_a618()) {
		return a618_gpu_ready();
	}
	return gpu_kept;
}

/*
 * The 3D core's clock now, as the SoC's frequency counter measures it, in MHz (28 ms, asleep); 0 when the GPU is
 * not up or its core has no power. For hakios_thermal.c's lines: the core's speed is the GMU's to set, and a GPU
 * slowed by heat is told apart from a slow frame only so.
 */
uint32_t
hakios_adreno_core_mhz(void)
{
	uint32_t hz;

	if (!gpu_kept || !core_is_on) {
		return 0;
	}
	hz = measure(GPUCC_DEBUG_GX_GFX3D);
	return hz == MEASURE_FAILED ? 0 : (hz + 500000) / 1000000;
}

/*
 * The thermal limiter's GPU frequency cap (drivers/board/thermal.c), on an A618 only: the levels from `*lowest` to `*top` (the
 * one the GPU was asked for at the start), false while the GPU is not up (or on an A660: its speed is not touched here).
 * hakios_adreno_set_cap(): the core is asked for no more than `max_level`; true when it is (or already was). Thread context only.
 */
bool
hakios_adreno_cap_range(uint32_t *lowest, uint32_t *top)
{
	return gpu_is_a618() && a618_gpu_cap_range(lowest, top);
}

bool
hakios_adreno_set_cap(uint32_t max_level)
{
	return gpu_is_a618() && a618_gpu_set_cap(max_level);
}

/* the speed the core was last asked for, in MHz (A618; 0 otherwise) */
uint32_t
hakios_adreno_cap_mhz(void)
{
	return gpu_is_a618() ? a618_gpu_cap_mhz() : 0;
}

/* pm_ddr=1 and pm_gpu=1 (cpufreq.c, ddr.c): how long ago the GPU was last given work, in ms; ~0 when it is not up (A618 only) */
uint32_t a618_gpu_idle_ms(void);
void a618_gpu_pm_screen(bool off);

uint32_t
hakios_adreno_idle_ms(void)
{
	return gpu_is_a618() ? a618_gpu_idle_ms() : ~0u;
}

/* the display went dark or lit (cpufreq.c, pm_screen=1): the GPU to its lowest level, and back */
void
hakios_adreno_pm_screen(bool off)
{
	if (gpu_is_a618()) {
		a618_gpu_pm_screen(off);
	}
}

/* The answers to msm's GET_PARAM (Linux's adreno_get_param for this GPU; the numbers are msm_drm.h's). */
bool
hakios_gpu_parameter(uint32_t which, uint64_t *value)
{
	if (gpu_is_a618()) {
		return a618_gpu_parameter(which, value);
	}
	if (gpu_profile == NULL) { return false; }
	switch (which) {
	case 0x01:                              /* GPU_ID: none, the chip ID says it */
	case 0x06:                              /* GMEM_BASE */
	case 0x08:                              /* PP_PGTABLE */
	case 0x09:                              /* FAULTS */
	case 0x0a:                              /* SUSPENDS */
	case 0x11:                              /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE */
		*value = gpu_profile->gmem_bytes;
		return true;
	case 0x03:                              /* CHIP_ID, with the speed bin above it */
		*value = GPU_CHIP_ID | (uint64_t)speed_bin << 32;
		return true;
	case 0x04:                              /* MAX_FREQ */
		*value = core_khz * 1000ull;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = gpu_profile->highest_bank_bit;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = 1;
		return true;
	case 0x0e:                              /* VA_START */
	case 0x0f:                              /* VA_SIZE */
		/*
		 * Addresses are ours to give, so without gpu_va these are refused, which is what
		 * Linux's msm does for a client that shares the GPU's own page tables. With the
		 * arg they say what the range the kernel allocates out of is -- see gpu_va above.
		 */
		if (gpu_va == 0) {
			return false;
		}
		*value = which == 0x0e ? GPU_ADDRESSES_START : GPU_ADDRESSES_SIZE;
		return true;
	default:
		return false;
	}
}

/*
 * Addresses for a buffer of so many bytes; 0: none left. The address is the buffer's from here
 * until hakios_gpu_address_free(): nothing moves a live buffer, which is what userspace is
 * promised when it asks MSM_INFO_GET_IOVA once and keeps the answer (as freedreno does).
 */
uint64_t
hakios_gpu_address(uint64_t size)
{
	if (gpu_is_a618()) {
		return a618_gpu_address(size);
	}
	/*
	 * (a size of 0, or one within a granule of 2^64, made a span of 0: an address given and not taken from the free
	 * list, given again to the next buffer, and its free later a hole of nothing that made the real one's look freed twice)
	 */
	if (size == 0 || size > UINT64_MAX - 2 * GPU_ADDRESS_GRANULE) {
		gpu_va_refused++;
		return 0;
	}
	size = gpu_address_span(size);
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= size) {
			uint64_t address = gpu_free[i].start;

			gpu_free[i].start += size;
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			gpu_va_used += size;
			gpu_va_live++;
			return address;
		}
	}
	gpu_va_refused++;
	return 0;
}

void
hakios_gpu_address_free(uint64_t address, uint64_t size)
{
	if (gpu_is_a618()) {
		a618_gpu_address_free(address, size);
		return;
	}
	unsigned at;

	size = gpu_address_span(size);
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	/* a range that overlaps one that is free already was given back twice: leave the list as it is, instead of merging it into nonsense */
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		printf("adreno: the addresses %#llx (%#llx bytes) are free already: not given back again\n", address, size);
		return;
	}
	gpu_va_used -= size;
	gpu_va_live--;
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	} else {
		/*
		 * These addresses are lost: there is no room to remember the hole, and handing
		 * them out again without remembering would hand out somebody's live buffer. It
		 * is counted rather than passed over in silence, because a program that makes
		 * and frees buffers in an order that leaves 1024 holes loses address space
		 * steadily and nothing else would say so.
		 */
		gpu_va_lost += size;
	}
	if (gpu_free_count > gpu_va_holes) {
		gpu_va_holes = gpu_free_count;
	}
}

/*
 * What the 3D core's address space holds, for whoever prints the GPU's numbers (gpu_va=1).
 * `largest` is the longest run of addresses still free -- what the biggest buffer that can
 * still be made is bounded by -- and `most` is the most holes there have ever been at once,
 * which is the distance to the one way this allocator fails: at 1024 it starts losing them.
 */
void
hakios_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost,
    uint32_t *refused)
{
	if (gpu_is_a618()) {
		a618_gpu_space(used, live, largest, holes, most, lost, refused);
		return;
	}
	*largest = 0;
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size > *largest) {
			*largest = gpu_free[i].size;
		}
	}
	*used = gpu_va_used;
	*live = gpu_va_live;
	*holes = gpu_free_count;
	*most = gpu_va_holes;
	*lost = gpu_va_lost;
	*refused = gpu_va_refused;
}

/* One 4K page of ours at an address of the 3D core's; after the last of a buffer's, hakios_gpu_mapped(). */
bool
hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	if (gpu_is_a618()) {
		return a618_gpu_map(address, phys, read_only);
	}
	return space_map(&core_space, address, phys, PTE_CORE | (read_only ? PTE_READ_ONLY : 0));
}

void
hakios_gpu_mapped(void)
{
	if (gpu_is_a618()) {
		a618_gpu_mapped();
		return;
	}
	space_commit(&core_space);
}

bool
hakios_gpu_unmap(uint64_t address, uint64_t size)
{
	if (gpu_is_a618()) {
		return a618_gpu_unmap(address, size);
	}
	uint32_t context = smmu_context(&core_space);

	for (uint64_t offset = 0; offset < size; offset += 4096) {
		space_map(&core_space, address + offset, 0, 0);
	}
	space_commit(&core_space);
	if (!gpu_kept) {
		return true;            /* (the GPU given back: its SMMU context is off, and its registers not to be touched) */
	}
	wr(smmu.base + context + SMMU_CB_TLBIASID, core_space.context);
	wr(smmu.base + context + SMMU_CB_TLBSYNC, 1);
	/* (the pages go back to the system once this returns: what the TLB held of them is gone first, 10 ms at most) */
	for (int i = 0; i < 1000 && (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
		spin_us(10);
	}
	if (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1) {
		printf("adreno: gpu: the SMMU's TLB did not say it had forgotten %#llx..%#llx: the 3D core may yet reach them, and they "
		    "stay its own\n", address, address + size);
		return false;
	}
	return true;
}

/* Memory that the 3D core and a program see without this processor's cache in between: out of that cache. */
void
hakios_gpu_to_memory(void *start, uint64_t size)
{
	if (gpu_is_a618()) {
		a618_gpu_to_memory(start, size);
		return;
	}
	to_memory((vm_offset_t)start, size);
}

/* How far the 3D core has got. */
bool
hakios_gpu_done(uint32_t fence)
{
	if (gpu_is_a618()) {
		return a618_gpu_done(fence);
	}
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);

	to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

/* What the core is doing (a618_gpu_sample); zeros for another core. */
void
hakios_gpu_sample(uint64_t out[8])
{
	if (gpu_is_a618()) {
		a618_gpu_sample(out);
	} else {
		bzero(out, 8 * sizeof(uint64_t));
	}
}

/* Called by every wait for a fence (a618_gpu_watchdog). */
void
hakios_gpu_watchdog(void)
{
	if (gpu_is_a618()) {
		a618_gpu_watchdog();
	}
}

/* The path of a submission (a618_gpu_fence_times); zeros for a core that does not keep it. */
void
hakios_gpu_fence_times(uint32_t fence, uint64_t out[8])
{
	if (gpu_is_a618()) {
		a618_gpu_fence_times(fence, out);
	} else {
		bzero(out, 8 * sizeof(uint64_t));
	}
}

void
hakios_gpu_note_enter(uint64_t enter_ns, uint64_t locked_ns, uint32_t pid)
{
	if (gpu_is_a618()) {
		a618_gpu_note_enter(enter_ns, locked_ns, pid);
	}
}

/* Whether the core's own interrupt wakes the waits (and not only their timers). */
bool
hakios_gpu_irq_on(void)
{
	return gpu_is_a618() && a618_gpu_irq_on();
}

/* A wait that had to wait has seen `fence` done (for the 5 s line "gpu fences"). */
void
hakios_gpu_noticed(uint32_t fence)
{
	if (gpu_is_a618()) {
		a618_gpu_noticed(fence);
	}
}

uint32_t
hakios_gpu_last(void)
{
	if (gpu_is_a618()) {
		return a618_gpu_last();
	}
	return gpu_fence;
}

/* The core is to write down what time it is: at one end of submission `fence`. */
static void
ring_time(uint32_t fence, uint32_t end)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30);       /* two words, a 64-bit register */
	ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	ring(0);
}

/* Add up the times of the submissions the core has finished since this was last done. */
static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	to_memory(core_scratch.memory, 4096);
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (done - gpu_timed > GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;           /* (the older ones have been written over) */
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };     /* (19.2 ticks a microsecond) */
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				/* "tl: q FENCE took US from US": what the core spent on that submission, and when it began by the
				 * GPU's always-on counter (19.2 MHz, as the processor's; from another origin, some 21525 s from mach
				 * time on redwood, so against iokit/Kernel/BoardGPU.cpp's tl: Q, when it was given, the gaps
				 * between submissions are what compare) */
				hakios_tl("tl: q %u took %llu from %llu\n", gpu_timed, ticks * 10 / 192, times[2 * slot] * 10 / 192);
			}

			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			gpu_timed_count++;
		}
	}
}

/*
 * How long the 3D core has worked since this was last asked, on how many submissions, and how
 * many of those took it under 0.1, 0.25, 0.5, 1, 2, 4 milliseconds and longer.
 */
void
hakios_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	if (gpu_is_a618()) {
		a618_gpu_worked(microseconds, submissions, by);
		return;
	}
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/* ns the last hakios_gpu_submit() calls waited for ring space (a618 only), cleared by asking; under the GPU lock */
uint64_t
hakios_gpu_ring_wait(void)
{
	return gpu_is_a618() ? a618_gpu_ring_wait() : 0;
}

/*
 * Command buffers for the 3D core to run, in order: each an address and a count of words. As
 * Linux's a6xx_submit puts them in the ring. Returns the submission's number; 0: the ring is
 * full and the core is not reading it.
 */
uint32_t
hakios_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	if (gpu_is_a618()) {
		return a618_gpu_submit(addresses, words, count);
	}
	uint32_t wanted, room = 0;

	if (count > RING_WORDS / 4) {
		return 0;               /* (more than the ring holds: and 26 + 4 x count wraps from 2^30 on) */
	}
	wanted = 26 + 4 * count;

	/*
	 * (the run is ending, or has given the GPU back: its core has no power, and a register of it would hang the bus. The
	 * caller holds the lock hakios_gpu_stop() is called under, so what it sees here stays so until it lets go; a
	 * submission that looked before taking the lock -- BoardGPU.cpp's externalMethod -- is turned away here.)
	 */
	if (!gpu_kept) {
		return 0;
	}

	for (int i = 0; i < 20000; i++) {
		room = (rd(gpu.base + CP_RB_RPTR) + RING_WORDS - ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_times();
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	ring_time(gpu_fence, 0);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_DEPTH);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_COLOR);
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
	}
	if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);      /* the time is the pipeline's, not the command processor's, which is ahead of it */
	}
	ring_time(gpu_fence, 1);
	ring_register(CP_SCRATCH_REG2, gpu_fence);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_FLUSH);
	ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_send();
	return gpu_fence;
}

/* A submission does not come back: what the 3D core and its SMMU context say. */
void
hakios_gpu_report(const char *why)
{
	if (gpu_is_a618()) {
		a618_gpu_report(why);
		return;
	}
	uint32_t context = smmu_context(&core_space);

	if (!gpu_kept) {
		printf("adreno: gpu: %s: the GPU has been given back: nothing of it is read\n", why);
		return;
	}

	printf("adreno: gpu: %s: submission %u is the last, the core has done %u; ring: read up to %u, written up to %u; status "
	    "%#x, interrupts %#x; command processor: fault %#x, interrupts %#x, protection %#x\n", why, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), rd(gpu.base + CP_RB_RPTR), ring_at,
	    rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT),
	    rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS));
	printf("adreno: gpu:   in the first command buffer at %#llx, %u words to go; in the second at %#llx, %u to go\n",
	    (uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE), rd(gpu.base + CP_IB1_REM_SIZE),
	    (uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE), rd(gpu.base + CP_IB2_REM_SIZE));
	step = 0;
	if (space_faulted(&core_space)) {
		wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);    /* so that the next one shows */
	}
}

/*
 * boot-arg gpu_recover=1: the 3D core is put back where step 20 and step 21 left it, and
 * everything it had been given is given up, so that the next submission is its own again.
 * Returns whether that worked; without the boot-arg, false at once and nothing is touched.
 *
 * Why it is worth doing: one submission the core never finishes otherwise costs the rest of the
 * run. gpuWait() (iokit/Kernel/BoardGPU.cpp) stops waiting for good after the first such
 * submission, and from then on every wait says at once that the GPU is not done -- so every
 * later submission "succeeds" and writes nothing, which reads like a measurement and is not
 * one. With this, a core that hangs costs one submission.
 *
 * What is done, and who says so (Linux, drivers/gpu/drm/msm/adreno/a6xx_gpu.c unless said
 * otherwise):
 *
 *   - the command processor is halted first, so that nothing more of the ring is fetched while
 *     the rest of this happens (a6xx_recover: "Halt SQE first", cp_sqe_cntl = 3; step 20 starts
 *     it with 1, and bit 0 is what runs it);
 *   - the GMU is told to keep the core powered whatever it makes of what follows (Linux sets
 *     the same word when its hang interrupt is about to look at a core that has stopped:
 *     a6xx_fault_detect_irq. Nothing has set it here, there being no interrupt of ours);
 *   - what the core has under way on the bus is let finish and nothing new is taken
 *     (a6xx_bus_clear_pending_transactions with gx_off, which a6xx_recover calls before it
 *     pulls the reset line: core_bus_halt(true) here, which also halts the core's own side);
 *   - the reset line of the core's own half (GX) is pulled and let go (a6xx_gpu_sw_reset, whose
 *     timings and read in between these are: the line is held for 100 us). Everything that was
 *     wedged is in that half -- the shader cores, the depth and colour pipeline, the caches,
 *     the command processor. The CX half is not reset, so the SMMU keeps its tables and the
 *     core's memory stays where it was mapped; nothing of ours has to be made again;
 *   - the ring is put back to where the core says it reads from, with nothing to read;
 *   - and the core is started again exactly as the steps start it: step 20's registers, its
 *     command processor, "initialize"; then step 21, out of secure mode and a word written to
 *     memory on command, which is that step's own proof that the core does as it is told. The
 *     zap shader stays where TrustZone put it -- Linux does not load it again either
 *     (a6xx_zap_shader_init keeps a flag) and asks the core to leave secure mode after every
 *     reset just the same.
 *
 * Not Linux's, and the reason this is behind a boot-arg: Linux never lets go of that reset line
 * on a part whose GMU runs firmware of its own. a6xx_recover() does the reset only for the a6xx
 * parts whose "GMU" is a wrapper with no firmware; on a part like this one it takes the whole
 * CX half's power away instead and starts from nothing, because its GMU is set up afresh every
 * time the GPU is woken. The one place Linux resets GX on a part with a real GMU is
 * a6xx_gmu_force_off() (a6xx_gmu.c), and there it pulls the line and leaves it pulled -- the CX
 * half is about to lose power anyway. Here the GMU is set up once, by steps 15 to 17, and never
 * spoken to again, so there is nothing of its state that a submission depends on; but whether a
 * GMU that was told none of this goes on believing it owns a core that has just been reset is a
 * question the phone answers, not the sources. So: with the boot-arg left out, none of this
 * runs and a wedge costs the run, exactly as before.
 *
 * Steps 20 and 21 are called as they are rather than copied, so that there is one list of the
 * core's registers and not two. That costs their two cx_ready() calls, which measure the
 * register bus's clock (some 28 ms each) and leave `quiet` false, so the recovery says every
 * register it writes. Once per hang, that is evidence rather than noise.
 */
bool
hakios_gpu_recover(void)
{
	if (gpu_is_a618()) {
		return a618_gpu_recover();
	}
	uint32_t fence_status;

	if (!gpu_kept || !gpu_recover) {
		return false;
	}
	if (gpu_recoveries >= GPU_RECOVERIES) {
		printf("adreno: gpu: the 3D core has been recovered %u times in this run already: no more\n", gpu_recoveries);
		return false;
	}
	gpu_recoveries++;
	step = 0;                               /* (the steps are over: no line of theirs waits for the loader any more) */
	newest_step = ~0u;

	wr(gpu.base + CP_SQE_CNTL, 3);
	wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 1);
	if (!core_bus_halt(true)) {
		/* (a reset pulled while the bus still has the core's transactions under way leaves the SMMU waiting for good) */
		printf("adreno: gpu: the core's bus did not say it had halted: not reset, the GPU is not waited for again\n");
		wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);        /* (so that the slumber at the end is not refused for it) */
		return false;
	}
	wr(gpu.base + RBBM_SW_RESET_CMD, 1);
	rd(gpu.base + RBBM_SW_RESET_CMD);       /* (Linux reads it back and waits, to be sure of the order) */
	sleep_us(101);
	wr(gpu.base + RBBM_SW_RESET_CMD, 0);
	rd(gpu.base + RBBM_SW_RESET_CMD);
	sleep_us(1);
	/*
	 * Whatever the GMU dropped of writes of ours while the core was wedged is forgotten, and its
	 * fence is put back where it lets them through -- Linux does both before it resets a core
	 * (a6xx_gmu_force_off, a6xx_gmu.c; nothing here has ever written the fence's control word, so
	 * zero is what it already holds). A fence gone to dropping writes would swallow every
	 * register step 20 writes below, silently, and the failure would then read as a core that
	 * does not start rather than as writes that never arrived. Hence also the status word in the
	 * line below: its bits are exactly those writes.
	 */
	fence_status = rd(gmu.base + GMU_AHB_FENCE_STATUS);
	wr(gmu.base + GMU_AHB_FENCE_STATUS_CLR, 7);
	wr(gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
	/*
	 * Where the ring stands is the core's word for it: a position left over from before would
	 * have it fetch words it has run already, or words of a submission that is being given up.
	 * The two positions are made equal, whatever it says, so there is nothing to fetch until
	 * something is submitted; step 20 then writes the ring's address and size again itself.
	 */
	ring_at = ring_sent = rd(gpu.base + CP_RB_RPTR) % RING_WORDS;
	wr(gpu.base + CP_RB_WPTR, ring_at);
	wr(gpu.base + RBBM_INT_CLEAR_CMD, rd(gpu.base + RBBM_INT_0_STATUS));    /* so that what is reported next is this core's */
	printf("adreno: gpu: the 3D core's half has been reset: status %#x, interrupts %#x, ring at %u; the GMU sees it busy: "
	    "%#x, and powered: %#x (bits 6 and 7 clear); it had dropped writes of ours: %#x\n", rd(gpu.base + RBBM_STATUS),
	    rd(gpu.base + RBBM_INT_0_STATUS), ring_at, rd(gmu.base + GMU_AO_GPU_CX_BUSY_STATUS),
	    rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS), fence_status);

	if (!step_core_start() || !step_core_commands()) {
		printf("adreno: gpu: THE 3D CORE DOES NOT TAKE COMMANDS AGAIN after the reset: it is given up for this run, as it "
		    "would have been without gpu_recover=1\n");
		wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
		quiet = true;
		return false;
	}
	wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
	quiet = true;                           /* (cx_ready() measures a clock, and measure_quietly() ends by clearing this) */

	/*
	 * And everything the core had been given is given up: the word by which it says how far it
	 * has got is set to the last submission's number, so that every wait outstanding ends. The
	 * submission that hung, and whatever was behind it in the ring, did not run and now never
	 * will; calling them done is what Linux does with the ring's fence when it recovers
	 * (msm_gpu.c, recover_worker: "advance the fence by one more to clear the faulting
	 * submit"), and it is the only answer that lets the waiters go. Their times go with them:
	 * a submission that did not run is not counted among those the core worked on.
	 */
	bzero((void *)core_scratch.memory, 4096);
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	to_memory(core_scratch.memory, 4096);
	gpu_timed = gpu_fence;
	printf("adreno: gpu: THE 3D CORE IS RECOVERED (%u time%s in this run); submissions up to %u are given up as done\n",
	    gpu_recoveries, gpu_recoveries == 1 ? "" : "s", gpu_fence);
	return true;
}

/* ---- all of it together ---------------------------------------------------------------------------- */

static bool(*const steps[])(void) = {
	step_outside, step_fuses, step_gpucc, step_cx_power, step_clocks, step_first_words, step_rscc, step_smmu,
	step_smmu_context, step_gmu_memory, step_trustzone, step_zap_signature, step_gmu_space, step_gmu_firmware,
	step_gmu_start, step_gmu_queues, step_core_power, step_core_space, step_zap_load, step_core_start, step_core_commands,
	step_frame,
};
#define STEPS                   ((uint32_t)(sizeof(steps) / sizeof(steps[0])))

/* ---- beside the steps: how warm the GPU is ------------------------------------------------------------------ */

/*
 * The SoC's temperature sensors report by themselves, in a block that is always on (dt: tsens1,
 * whose readings are at 0xc265000; Linux's tsens-v2.c): a status word a sensor, the last reading
 * in its low 12 bits, signed, in tenths of a degree, and bit 21 when there is one. Sensors 1 and
 * 2 sit at the GPU (dt: gpuss-0, gpuss-1). Read, never written: once a minute while the GPU is
 * kept, for the line beside the kernel's line about memory (osfmk/arm64/loader_return.c). A
 * sensor caught between two readings has none for a moment and is asked again; one that still
 * has none is put down as -273.0.
 */
static struct block tsens = { "tsens1", 0, 0x200 };                     /* soc: adreno { } tsens; 0: none to read */
#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
#define TSENS_VALID             (1u << 21)

void
hakios_adreno_minute(void)
{
	if (gpu_is_a618()) {
		a618_adreno_minute();
		return;
	}
	int32_t tenths[2];

	if (!gpu_kept || tsens.phys == 0) {
		return;
	}
	need(&tsens);
	for (unsigned i = 0; i < 2; i++) {
		tenths[i] = -2730;
		for (unsigned again = 0; again < 16 && tenths[i] == -2730; again++) {
			uint32_t status = rd(tsens.base + TSENS_STATUS(1 + i));

			if (status & TSENS_VALID) {
				tenths[i] = (int32_t)(status << 20) >> 20;
			}
		}
	}
	printf("adreno: the GPU's sensors read %d.%d and %d.%d degrees; its clock is set to %u MHz\n", tenths[0] / 10,
	    tenths[0] % 10 < 0 ? -(tenths[0] % 10) : tenths[0] % 10, tenths[1] / 10,
	    tenths[1] % 10 < 0 ? -(tenths[1] % 10) : tenths[1] % 10, core_khz / 1000);
}

/* ---- beside the steps: what the firmware left the display doing (boot-arg display_probe=1) ---------------- */

/*
 * The panel is a DSI video panel (dt: qcom,mdss_dsi_m20_36_02_0a_dsc_vid: 1080 x 2400 at 120
 * frames a second, 2432 lines with the porches; or at 60 with a longer vertical front porch):
 * the display controller sends it the framebuffer over and over at the rate of its timing
 * registers, which nobody has touched since the firmware. This reads them. Each read is behind
 * a check that what it reads has its clock: the bus clock of the display's clock controller (by
 * GCC, which answers always; the firmware leaves it off, Linux keeps it on always, and so it is
 * turned on here: one write), in that controller the display block's power switch and the bus
 * clock of its registers (the firmware set the panel going and took that clock away again; it
 * is turned on here: the other write, and the last), then the timing of the interface the panel
 * hangs on (Linux's dpu_hw_intf.c has the registers' meaning) and its two counters, read twice a
 * known time apart: how many frames a second the panel is really sent. Neither clock is turned
 * off again. Every access is announced and waited for (adreno_pause), as in the newest step.
 *
 * Seen: 476 clocks a line (360 of them picture: the panel takes it compressed three to one),
 * 2432 lines a frame of which 2400 are shown, and 119.93 frames a second: the panel runs in
 * its 120 Hz mode, whatever is put into the framebuffer 60 times a second. The two counters
 * count although the register that enables them reads 0; the line counter goes from 0 to 2431,
 * 429 lines in 1.47 ms. (The first clock is found off again by the next kernel.)
 */
static struct block dispcc = { "dispcc", 0, 0x4000 };                   /* soc: clocks { } dispcc */
static struct block disp_intf;                                          /* the interface the panel hangs on */
#define GCC_DISP_AHB_CBCR       (hakios_board()->clocks.gcc_disp_ahb_cbcr)      /* gcc_disp_ahb_clk */
/*
 * Where the clocks and the panel's interface are differs between SoCs (on shima the DSI interfaces are
 * intf1 and intf2 at 0x6b800 and 0x6c000 in the display block; yupik has its one elsewhere), so it is
 * the board's data: its soc.dtsi, clocks { } and display { } intf1.
 */
struct display_layout {
	uint32_t core_gdscr, pclk0_cbcr, mdp_cbcr, ahb_cbcr;
	uint32_t intf_page, intf_at;                    /* the interface's page, and its registers within it */
};
/* the board's (board/board.h: clocks { } and display { } of its SoC's file), once display_layout_known() has said yes */
static struct display_layout display_of_board;
static const struct display_layout *display = &display_of_board;
static bool display_block_up(void);        /* (below, beside hakios_display_scan_start) */

static bool
display_layout_known(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->display.intf == 0 || board->clocks.dispcc == 0) {
		return false;
	}
	gcc.phys = board->clocks.gcc;
	dispcc.phys = board->clocks.dispcc;
	display_of_board = (struct display_layout){
		.core_gdscr = board->clocks.dispcc_mdss_gdscr, .pclk0_cbcr = board->clocks.dispcc_mdss_pclk0_cbcr,
		.mdp_cbcr = board->clocks.dispcc_mdss_mdp_cbcr, .ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr,
		.intf_page = board->display.intf & ~0xfffu, .intf_at = board->display.intf & 0xfffu,
	};
	return true;
}
#define DISPCC_MDSS_CORE_GDSCR  (display->core_gdscr)
#define DISPCC_MDSS_PCLK0_CBCR  (display->pclk0_cbcr)
#define DISPCC_MDSS_MDP_CBCR    (display->mdp_cbcr)
#define DISPCC_MDSS_AHB_CBCR    (display->ahb_cbcr)
#define INTF_TIMING_ENGINE_EN   (display->intf_at + 0x000)
#define INTF_HSYNC_CTL          (display->intf_at + 0x008)      /* clocks a line << 16 | of which the pulse */
#define INTF_VSYNC_PERIOD       (display->intf_at + 0x00c)      /* clocks a frame */
#define INTF_DISPLAY_V_START    (display->intf_at + 0x01c)      /* clocks before the first line shown, and */
#define INTF_DISPLAY_V_END      (display->intf_at + 0x024)      /* ... up to the last */
#define INTF_DISPLAY_HCTL       (display->intf_at + 0x03c)
#define INTF_FRAME_LINE_COUNT_EN (display->intf_at + 0x0a8)
#define INTF_FRAME_COUNT        (display->intf_at + 0x0ac)
#define INTF_LINE_COUNT         (display->intf_at + 0x0b0)

/* ---- display_probe=2: how the firmware built the display pipeline (read only; display_probe=1's two writes happen first) ---- */

/*
 * Wanted: whether the display block can fetch a surface of ours by itself (a pipe's own scaler 828 x 1792 -> 1080 x 2340) instead
 * of the CPU copying it. For that one needs to know which source pipe (SSPP), control (CTL), mixer (LM) and ping-pong the
 * firmware used, and what it left in them. The layout is the phone's device tree (qcom,mdss_mdp@ae00000, offsets from the
 * block's start; sdmmagpie, SDE 5.x), the registers' meaning Linux's dpu_hw_sspp.c, dpu_hw_ctl.c, dpu_hw_lm.c, dpu_hw_util.h
 * (QSEED3) and dpu_hw_pingpong.c. Nothing here is written. Every block is announced before it is read (the loader keeps the
 * line), the pipes last: a pipe whose clock is gated could hang the bus, and then everything before is in the log.
 * Each block is also printed as raw words (only the quarters that are not all zero: "+offset: w0 w1 w2 w3"), so a wrong guess
 * of mine at a register's place costs only a label, not the fact.
 */
#define DPU_SDE_OFF             0x6b800u        /* qcom,sde-intf-off[1]: board.display.intf minus this is the block's start */
#define DPU_SIZE                0x84208u        /* mdp_phys' length */
#define DPU_TOP                 0x1000u         /* qcom,sde-off, qcom,sde-len 0x45c */
#define DPU_TOP_LEN             0x45cu
static const uint32_t dpu_ctl[] = { 0x2000, 0x2200, 0x2400, 0x2600, 0x2800, 0x2a00 };       /* qcom,sde-ctl-off, -size 0x1e0 */
#define DPU_CTL_LEN             0x1e0u
static const uint32_t dpu_lm[] = { 0x45000, 0x46000, 0x47000, 0x48000 };                    /* qcom,sde-mixer-off, -size 0x320 */
#define DPU_LM_LEN              0x320u
static const uint32_t dpu_sspp[] = { 0x5000, 0x7000, 0x25000, 0x27000, 0x29000 };           /* "vig", "vig", "dma", "dma", "dma" */
static const char *const dpu_sspp_name[] = { "vig0", "vig1", "dma0", "dma1", "dma2" };
#define DPU_SSPP_LEN            0x1f0u          /* qcom,sde-sspp-src-size */
#define DPU_QSEED               0xa00u          /* qcom,sde-sspp-qseed-off ("qseedv3lite"), vig only */
#define DPU_QSEED_LEN           0x100u
static const uint32_t dpu_intf[] = { 0x6b000, 0x6b800, 0x6c000, 0x6c800 };                  /* qcom,sde-intf-off, -size 0x2b8 */
#define DPU_INTF_LEN            0x2b8u
#define DPU_PP_LEN              0xd4u           /* qcom,sde-pp-off 0x71000 + n * 0x800 */
#define DPU_FB_BASE             0x9c000000u     /* the loader's fb-base (board.dts); the firmware's pipe should point at it */
#define DPU_FB_SPAN             0x01000000u
/* the apps SMMU's stream of the display: phone.dts iommus = <&apps_smmu 0x800 0x440> */
#define DPU_STREAM              0x800u
#define DPU_STREAM_MASK         0x440u

static vm_offset_t dpu_at;

/* the words of [offset, offset + length) of the display block that are not zero, four to a line */
static void
dpu_dump(const char *name, uint32_t offset, uint32_t length)
{
	printf("adreno: dpu: %s at +%#x, %#x long\n", name, offset, length);
	for (uint32_t at = 0; at < length; at += 16) {
		uint32_t w[4] = { 0 };
		bool any = false;

		for (uint32_t i = 0; i < 4 && at + 4 * i < length; i++) {
			w[i] = rd(dpu_at + offset + at + 4 * i);
			any = any || w[i] != 0;
		}
		if (any) {
			printf("adreno: dpu: %s +%03x: %08x %08x %08x %08x\n", name, at, w[0], w[1], w[2], w[3]);
		}
	}
}

/*
 * The display's stream in the apps SMMU (phone.dts: iommus <&apps_smmu 0x800 0x440>): the firmware's context bank for it, and a
 * walk through that context's stage 1 tables (4K granule; the tables are in RAM, read through a mapping of their page). What the
 * display block may fetch is what these map: the scan-out below only points a pipe at memory that they map to itself
 * (virtual == physical, which is what a pipe's address is: the firmware gave it 0x9c000000 for its own framebuffer).
 */
static struct {
	bool known, bypass;                     /* found; the context passes addresses through (no stage 1) */
	vm_offset_t base;                       /* the SMMU's registers (all of its megabyte) */
	uint32_t context, sctlr, tcr, tcr2, cbar, s2cr, fsr;
	uint64_t ttbr0;
	uint64_t mapped_phys;                   /* the table page mapped now ... */
	vm_offset_t mapped;                     /* ... and where */
} dpu_cb;

static bool
dpu_smmu_open(void)
{
	const struct hakios_board *board = hakios_board();
	struct block smmu = { "apps smmu", board->smmu.apps, 0x100000 };
	uint32_t idr0, idr1, page, pages, matches, cb;
	vm_offset_t context;

	if (dpu_cb.known) {
		return true;
	}
	if (board->smmu.apps == 0) {
		return false;
	}
	need(&smmu);
	if (smmu.base == 0) {
		return false;
	}
	idr0 = rd(smmu.base + SMMU_IDR0);
	idr1 = rd(smmu.base + SMMU_IDR1);
	page = idr1 >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (idr1 >> 28 & 7);
	matches = idr0 & 0xff;
	if (2 * pages * page != 0x100000 || (rd(smmu.base + SMMU_SCR0) & 1u << 3)) {
		return false;                   /* (the layout is not the one read here) */
	}
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu.base + SMMU_SMR(n)), s2cr = rd(smmu.base + SMMU_S2CR(n));

		if (!(smr >> 31) || ((smr & 0x7fff) ^ DPU_STREAM) & ~(smr >> 16 & 0x7fff) & 0x7fff) {
			continue;
		}
		dpu_cb.s2cr = s2cr;
		dpu_cb.bypass = (s2cr >> 16 & 3) == 1;
		if ((s2cr >> 16 & 3) == 2) {
			return false;           /* (faults: the display gets nothing) */
		}
		if (dpu_cb.bypass) {
			dpu_cb.known = true;
			return true;
		}
		cb = s2cr & 0xff;
		dpu_cb.context = cb;
		dpu_cb.base = smmu.base;
		dpu_cb.cbar = rd(smmu.base + page + 4 * cb);
		context = smmu.base + pages * page + cb * page;
		dpu_cb.sctlr = rd(context + SMMU_CB_SCTLR);
		dpu_cb.ttbr0 = (uint64_t)rd(context + SMMU_CB_TTBR0 + 4) << 32 | rd(context + SMMU_CB_TTBR0);
		dpu_cb.tcr = rd(context + SMMU_CB_TCR);
		dpu_cb.tcr2 = rd(context + SMMU_CB_TCR2);
		dpu_cb.fsr = rd(context + SMMU_CB_FSR);
		printf("adreno: dpu: smmu context %u (page %#x): cbar %#x sctlr %#x (bit 0: stage 1 %s) tcr %#x tcr2 %#x ttbr0 %#llx "
		    "mair %#x/%#x fsr %#x\n", cb, page, dpu_cb.cbar, dpu_cb.sctlr, dpu_cb.sctlr & 1 ? "on" : "OFF: bypass", dpu_cb.tcr,
		    dpu_cb.tcr2, dpu_cb.ttbr0, rd(context + SMMU_CB_MAIR0), rd(context + SMMU_CB_MAIR1), dpu_cb.fsr);
		/* stage 1 off: what comes in goes out; otherwise the tables decide */
		dpu_cb.bypass = !(dpu_cb.sctlr & 1);
		dpu_cb.known = true;
		return true;
	}
	return false;
}

static uint64_t
dpu_table_word(uint64_t phys)
{
	if (dpu_cb.mapped == 0 || dpu_cb.mapped_phys != (phys & ~0xfffull)) {
		dpu_cb.mapped = ml_io_map((vm_offset_t)(phys & ~0xfffull), 0x1000);
		dpu_cb.mapped_phys = phys & ~0xfffull;
	}
	if (dpu_cb.mapped == 0) {
		return 0;
	}
	return (uint64_t)rd(dpu_cb.mapped + (phys & 0xffc) + 4) << 32 | rd(dpu_cb.mapped + (phys & 0xffc));
}

/*
 * One address through the tables (4K granule, TTBR0): whether it is mapped and, if so, where to (*pa), and in either case how
 * many bytes from it the same descriptor goes on (*span: a page, a 2 MB or 1 GB block, or the hole of an invalid entry).
 * *attr: the descriptor's attribute bits (access flag, shareability, access permission, XN, the memory type index).
 */
static bool
dpu_lookup(uint64_t va, uint64_t *pa, uint64_t *span, uint64_t *attr)
{
	uint32_t bits = 64 - (dpu_cb.tcr & 63);
	int level = bits > 39 ? 0 : bits > 30 ? 1 : 2;
	uint64_t table = dpu_cb.ttbr0 & 0xffffffffffe0ull;

	*span = 0x1000;
	if ((dpu_cb.tcr >> 14 & 3) != 0 || va >> bits != 0) {
		*span = 1ull << 30;
		return false;                   /* (a granule that is not read here, or outside the range of TTBR0) */
	}
	for (;; level++) {
		uint32_t shift = 12 + 9 * (3 - level);
		uint64_t unit = 1ull << shift, d = dpu_table_word(table + 8 * ((va >> shift) & 0x1ff));

		*span = unit - (va & (unit - 1));
		if (!(d & 1) || (level == 0 && !(d & 2)) || (level == 3 && !(d & 2))) {
			return false;
		}
		if (level < 3 && (d & 2)) {
			table = d & 0xfffffffff000ull;
			continue;
		}
		*pa = (d & 0xfffffffff000ull & ~(unit - 1)) + (va & (unit - 1));
		*attr = d & ~0xfffffffff000ull;
		return true;
	}
}

/* every page of [phys, phys + length) maps to itself in the display's context (or the context lets everything through) */
static bool
dpu_identity(uint64_t phys, uint64_t length)
{
	if (!dpu_smmu_open()) {
		return false;
	}
	if (dpu_cb.bypass) {
		return true;
	}
	for (uint64_t va = phys & ~0xfffull; va < phys + length;) {
		uint64_t pa, span, attr;

		if (!dpu_lookup(va, &pa, &span, &attr) || pa != va) {
			return false;
		}
		va += span;
	}
	return true;
}

static void
dpu_run_line(const char *what, uint64_t from, uint64_t to, bool mapped, uint64_t pa, uint64_t attr)
{
	if (mapped) {
		printf("adreno: dpu: smmu %s: %#llx..%#llx -> %#llx%s attr %#llx\n", what, from, to, pa, pa == from ? " (identity)" : "", attr);
	} else {
		printf("adreno: dpu: smmu %s: %#llx..%#llx UNMAPPED\n", what, from, to);
	}
}

/* [from, to) in runs of one kind (mapped to itself, to somewhere else with the same offset, or not at all), at most `max` lines */
static void
dpu_walk_report(const char *what, uint64_t from, uint64_t to, unsigned max)
{
	uint64_t va = from, start = from, start_pa = 0, start_attr = 0, identity = 0, mapped = 0;
	bool start_mapped = false, have = false;
	unsigned runs = 0;

	while (va < to) {
		uint64_t pa = 0, span = 0, attr = 0;
		bool ok = dpu_lookup(va, &pa, &span, &attr);

		if (!have || ok != start_mapped || (ok && (pa - va != start_pa - start || attr != start_attr))) {
			if (have && runs++ < max) {
				dpu_run_line(what, start, va, start_mapped, start_pa, start_attr);
			}
			start = va;
			start_pa = pa;
			start_attr = attr;
			start_mapped = ok;
			have = true;
		}
		if (span > to - va) {
			span = to - va;
		}
		if (ok) {
			mapped += span;
			identity += pa == va ? span : 0;
		}
		va += span;
	}
	if (have && runs++ < max) {
		dpu_run_line(what, start, to, start_mapped, start_pa, start_attr);
	}
	printf("adreno: dpu: smmu %s: %llu of %llu KB mapped, %llu KB of them to themselves, %u runs%s\n", what, mapped >> 10,
	    (to - from) >> 10, identity >> 10, runs, runs > max ? " (more than shown)" : "");
}

/* display_probe=2: the context, the framebuffer's range, and where in the address space anything is mapped */
static void
dpu_smmu_report(void)
{
	if (!dpu_smmu_open()) {
		printf("adreno: dpu: smmu: the display's stream has no usable context here\n");
		return;
	}
	if (dpu_cb.bypass) {
		printf("adreno: dpu: smmu: the display's stream passes addresses through (s2cr %#x, stage 1 off or bypass)\n", dpu_cb.s2cr);
		return;
	}
	printf("adreno: dpu: smmu: tcr says %u bits of address, granule code %u (0: 4K), first level %d\n", 64 - (dpu_cb.tcr & 63),
	    dpu_cb.tcr >> 14 & 3, 64 - (int)(dpu_cb.tcr & 63) > 39 ? 0 : 64 - (int)(dpu_cb.tcr & 63) > 30 ? 1 : 2);
	dpu_walk_report("fb range", DPU_FB_BASE, DPU_FB_BASE + 0x01800000u, 12);
	dpu_walk_report("0..4G", 0, 0x100000000ull, 40);
	dpu_walk_report("4G..64G", 0x100000000ull, 0x1000000000ull, 12);
}

#define R(block, off) rd(dpu_at + (block) + (off))

static void
dpu_pipeline(void)
{
	const struct hakios_board *board = hakios_board();
	struct block mdp = { "mdp", board->display.intf - DPU_SDE_OFF, DPU_SIZE };
	char name[16];

	need(&mdp);
	if (mdp.base == 0) {
		printf("adreno: dpu: the display block cannot be mapped\n");
		return;
	}
	dpu_at = mdp.base;
	printf("adreno: dpu: THE DISPLAY BLOCK at %#x: hw version %#x (mdp clock %#x)\n", mdp.phys, rd(dpu_at),
	    rd(dispcc.base + DISPCC_MDSS_MDP_CBCR));
	if (rd(dispcc.base + DISPCC_MDSS_MDP_CBCR) & CBCR_OFF) {
		/* the firmware took it away: the pipes are behind it and hang the bus. Nothing in that block is read. */
		printf("adreno: dpu: the mdp clock is off: nothing is read behind it\n");
		return;
	}
	/* the top: which interface is wired to what (DISP_INTF_SEL +0x004: 3 bits an interface), split display, clock gating */
	dpu_dump("top", DPU_TOP, DPU_TOP_LEN);
	printf("adreno: dpu: top: disp_intf_sel %#x (intf1 = bits [11:8]? the raw words are above)\n", R(DPU_TOP, 0x004));
	for (int i = 0; i < 4; i++) {
		snprintf(name, sizeof(name), "intf%d", i);
		dpu_dump(name, dpu_intf[i], DPU_INTF_LEN);
	}
	/* the ping-pongs: tear check, autorefresh (cmdpanel.c's), and the rest of them */
	for (int i = 0; i < 4; i++) {
		snprintf(name, sizeof(name), "pp%d", i);
		dpu_dump(name, 0x71000 + 0x800 * i, DPU_PP_LEN);
		printf("adreno: dpu: pp%d: tear_check_en %#x sync_config_vsync %#x autorefresh %#x line_count %u\n", i,
		    R(0x71000 + 0x800 * i, 0x000), R(0x71000 + 0x800 * i, 0x004), R(0x71000 + 0x800 * i, 0x030),
		    R(0x71000 + 0x800 * i, 0x02c));
	}
	/* the controls: CTL_LAYER(lm) +4 lm, TOP +0x14, FLUSH +0x18, START +0x1c, LAYER_EXT +0x40.., INTF_ACTIVE +0xf4, ... */
	for (unsigned i = 0; i < 6; i++) {
		uint32_t c = dpu_ctl[i];

		snprintf(name, sizeof(name), "ctl%u", i);
		dpu_dump(name, c, DPU_CTL_LEN);
		printf("adreno: dpu: ctl%u: layer lm0 %#x lm1 %#x, ext lm0 %#x lm1 %#x, ext2 lm0 %#x, ext3 lm0 %#x; top %#x flush %#x "
		    "start %#x prepare %#x intf_active %#x intf_flush %#x intf_master %#x fetch_active %#x merge3d %#x\n", i,
		    R(c, 0x00), R(c, 0x04), R(c, 0x40), R(c, 0x44), R(c, 0x70), R(c, 0xa0), R(c, 0x14), R(c, 0x18), R(c, 0x1c),
		    R(c, 0xd0), R(c, 0xf4), R(c, 0x110), R(c, 0x134), R(c, 0xfc), R(c, 0xe4));
	}
	/* the mixers: OP_MODE +0, OUT_SIZE +4 (height << 16 | width), BORDER_COLOR +8, stage n's blend at +0x20 + 0x18 n */
	for (unsigned i = 0; i < sizeof(dpu_lm) / sizeof(dpu_lm[0]); i++) {
		uint32_t m = dpu_lm[i];

		snprintf(name, sizeof(name), "lm%u", i);
		dpu_dump(name, m, DPU_LM_LEN);
		printf("adreno: dpu: lm%u: op_mode %#x out %ux%u border %#x stage0 blend %#x %#x %#x, stage1 blend %#x %#x %#x\n", i,
		    R(m, 0x00), R(m, 0x04) & 0xffff, R(m, 0x04) >> 16, R(m, 0x08), R(m, 0x20), R(m, 0x24), R(m, 0x28), R(m, 0x38),
		    R(m, 0x3c), R(m, 0x40));
	}
	/* the apps SMMU, the display's stream: is there a match register for it, and what does it do (translate / bypass / fault) */
	if (board->smmu.apps != 0) {
		struct block smmu = { "apps smmu", board->smmu.apps, 0x1000 };

		need(&smmu);
		if (smmu.base) {
			uint32_t scr0 = rd(smmu.base + SMMU_SCR0), idr0 = rd(smmu.base + SMMU_IDR0), matches = idr0 & 0xff, found = 0;

			printf("adreno: dpu: apps smmu: scr0 %#x idr0 %#x (%u match registers, bit 3 of scr0: 16 bit streams)\n", scr0,
			    idr0, matches);
			for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
				uint32_t smr = rd(smmu.base + SMMU_SMR(n)), s2cr = rd(smmu.base + SMMU_S2CR(n));
				uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

				if ((smr >> 31) && ((stream ^ DPU_STREAM) & ~mask) == 0) {
					printf("adreno: dpu: apps smmu: match %u covers the display's stream %#x/%#x: stream %#x mask %#x "
					    "s2cr %#x (%s, context %u)\n", n, DPU_STREAM, DPU_STREAM_MASK, stream, mask, s2cr,
					    (s2cr >> 16 & 3) == 0 ? "TRANSLATED" : (s2cr >> 16 & 3) == 1 ? "bypass" : "fault", s2cr & 0xff);
					found++;
				}
			}
			printf("adreno: dpu: apps smmu: %u match registers cover stream %#x (none: the display's accesses are not "
			    "matched: scr0 bit 10 or a default decides)\n", found, DPU_STREAM);
			dpu_smmu_report();
		}
	}
	/* the pipes, last. src_size/img_size are height << 16 | width, xy y << 16 | x; stride0 [15:0], stride1 [31:16] */
	for (unsigned i = 0; i < sizeof(dpu_sspp) / sizeof(dpu_sspp[0]); i++) {
		uint32_t s = dpu_sspp[i], addr, size, img, xy, out, outxy, stride, format, unpack, opmode;

		printf("adreno: dpu: %s about to be read at %#x\n", dpu_sspp_name[i], mdp.phys + s);
		snprintf(name, sizeof(name), "%s", dpu_sspp_name[i]);
		dpu_dump(name, s, DPU_SSPP_LEN);
		size = R(s, 0x00);
		img = R(s, 0x04);
		xy = R(s, 0x08);
		out = R(s, 0x0c);
		outxy = R(s, 0x10);
		addr = R(s, 0x14);
		stride = R(s, 0x24);
		format = R(s, 0x30);
		unpack = R(s, 0x34);
		opmode = R(s, 0x38);
		printf("adreno: dpu: %s: src %ux%u at (%u,%u) of image %ux%u -> out %ux%u at (%u,%u); addr0 %#x%s addr1 %#x stride %u/%u "
		    "format %#x unpack %#x op_mode %#x constant color %#x excl %#x\n", dpu_sspp_name[i], size & 0xffff, size >> 16,
		    xy & 0xffff, xy >> 16, img & 0xffff, img >> 16, out & 0xffff, out >> 16, outxy & 0xffff, outxy >> 16, addr,
		    addr - DPU_FB_BASE < DPU_FB_SPAN ? " (THE LOADER'S FRAMEBUFFER)" : "", R(s, 0x18), stride & 0xffff, stride >> 16,
		    format, unpack, opmode, R(s, 0x3c), R(s, 0x50));
		if (i < 2) {
			snprintf(name, sizeof(name), "%s.qseed", dpu_sspp_name[i]);
			dpu_dump(name, s + DPU_QSEED, DPU_QSEED_LEN);
			printf("adreno: dpu: %s: scaler version %#x op_mode %#x (bit 0: on) phase step y h %#x v %#x uv h %#x v %#x "
			    "(1 << 21 is 1:1) src %#x dst %#x\n", dpu_sspp_name[i], R(s + DPU_QSEED, 0x00), R(s + DPU_QSEED, 0x04),
			    R(s + DPU_QSEED, 0x1c), R(s + DPU_QSEED, 0x20), R(s + DPU_QSEED, 0x24), R(s + DPU_QSEED, 0x28),
			    R(s + DPU_QSEED, 0x54), R(s + DPU_QSEED, 0x5c));
		}
	}
	printf("adreno: dpu: done: nothing was written\n");
}
#undef R

/*
 * ---- the scan-out: the display block fetches a surface of ours itself (boot-arg fb_scanout, iokit/MiniIOMobileFramebuffer.cpp) ----
 *
 * display_probe=2 on the Mi 9T (logs/115021-run.log) found the firmware's pipeline: vig0 fetches 1080 x 2340 from 0x9c000000 (the
 * loader's framebuffer, stride 4320, format 0x237ff: ARGB8888, tight) into mixer 0 stage 0 (ctl0 layer lm0 0x1000005), ctl0 feeds
 * intf1, ping-pong 0 does the tear check and (ours: panel_autorefresh=2) the autorefresh. A frame goes out when ctl0's flush has
 * been taken over at a frame start. So a surface is shown by writing vig0's source registers and the address and flushing vig0
 * (bit 0 of CTL_FLUSH, "SDE_CTL_FLUSH_VIG0"), nothing else: the registers latch together at the next frame; the pipe goes on
 * fetching the old surface until then.
 *
 * Mode 1 (fb_scanout=1): the surface, as it is (828 x 1792), at the panel's top left, the rest of the mixer black: no scaler is
 * used, so this shows whether the fetch, the SMMU and the flush work. Mode 2: the scaler of vig0 (QSEED3 lite at +0xa00) scales it
 * to the panel. Its registers are laid out here from the reset values the probe read, not from a source (Linux's QSEED3 layout has
 * other offsets for the other QSEED3), and the coefficient tables are not loaded (the firmware never used the scaler): expect
 * to iterate on mode 2 with what it logs.
 *
 * Nothing here is entered before hakios_display_scanout_open() has checked that vig0 is as the probe saw it.
 */
#define DPU_CTL0                0x2000u
#define DPU_CTL_FLUSH           0x018u
#define DPU_FLUSH_VIG0          (1u << 0)
#define DPU_CTL_START           0x01cu          /* Linux's CTL_START: sends a frame; written only to shake a flush that was not taken */
#define DPU_VIG0                0x5000u
#define SSPP_SRC_SIZE           0x000u
#define SSPP_SRC_IMG_SIZE       0x004u
#define SSPP_SRC_XY             0x008u
#define SSPP_OUT_SIZE           0x00cu
#define SSPP_OUT_XY             0x010u
#define SSPP_SRC0_ADDR          0x014u
#define SSPP_SRC_YSTRIDE0       0x024u
#define SSPP_SRC_FORMAT         0x030u
#define SSPP_REQ_PIXELS_C0      0x108u          /* the pixel extension's request: what is read, height << 16 | width */
#define SSPP_REQ_PIXELS_C12     0x118u
#define SSPP_REQ_PIXELS_C3      0x128u
#define SRC_FORMAT_ALPHA        (1u << 8)
#define DPU_QSEED               0xa00u
#define QSEED_OP_MODE           0x004u
#define QSEED_PRELOAD           0x020u          /* (Linux's QSEED3 layout, dpu_hw_util.c; scaler version 0x2004 here) */
#define QSEED_SRC_SIZE_Y_RGB_A  0x040u
#define QSEED_SRC_SIZE_UV       0x044u
#define QSEED_DST_SIZE          0x048u
#define QSEED_PHASE_INIT_Y_H    0x090u          /* ... Y V, UV H, UV V after it */
#define QSEED_STEP(n)           (0x010u + 4 * (n))      /* Y h, Y v, UV h, UV v: 1 << 21 is 1:1 (the reset value) */
#define QSEED_WORDS             28u                     /* of the scaler's registers, from +0, said back after it is programmed */

bool hakios_display_scan_start(void);   /* (below) */

static const uint32_t scanout_regs[] = { SSPP_SRC_SIZE, SSPP_SRC_IMG_SIZE, SSPP_SRC_XY, SSPP_OUT_SIZE, SSPP_OUT_XY, SSPP_SRC0_ADDR,
	SSPP_SRC_YSTRIDE0, SSPP_SRC_FORMAT, SSPP_REQ_PIXELS_C0, SSPP_REQ_PIXELS_C12, SSPP_REQ_PIXELS_C3, DPU_QSEED + QSEED_OP_MODE,
	DPU_QSEED + QSEED_STEP(0), DPU_QSEED + QSEED_STEP(1), DPU_QSEED + QSEED_STEP(2), DPU_QSEED + QSEED_STEP(3) };
#define SCANOUT_REGS (sizeof(scanout_regs) / sizeof(scanout_regs[0]))

/*
 * fb_video_pipe=1 (MiniIOMobileFramebuffer.cpp; iokit/fb_video.h): a video frame is shown with the surface of the frame on vig0, and the
 * video on vig1 under it, in one flush. vig1 fetches a copy of the video's two planes (NV12, 8 bit, linear, in the driver's slot), scales
 * it (QSEED3 lite at +0xa00, bilinear, as dpu_hw_setup_scaler3) and converts it to RGB in its CSC10 block (+0x1a00: BT.601 limited, Linux's
 * dpu_csc10_YUV2RGB_601L, dpu_hw_util.c). Mixer 0 blends vig1 at stage 2 (DPU_STAGE_2: blend regs LM+0x50) and vig0 at stage 3 (LM+0x68)
 * over it by vig0's premultiplied alpha (dpu_crtc.c _dpu_crtc_setup_blend_cfg: FG_CONST | BG_FG_PIXEL | BG_INV = 0x600). CTL_LAYER(lm0)
 * field of a pipe is the stage's enum + 1 (dpu_hw_ctl.c setup_blendstage): vig1 field 4, vig0 field 5. The flush bits are the pipes', the
 * mixer's and CTL_FLUSH_MASK_CTL (dpu_hw_ctl.c update_pending_flush_*): 0x20043, one CTL_FLUSH write for all of them.
 * Left (the next frame without a video, the restore, the quiesce): vig1, the two stage blends and CTL_LAYER as they were saved, with the
 * same flush. The registers are the firmware's as saved at hakios_display_video_open(); the QoS of vig1 is not programmed (the vig0 QoS
 * is off by default, fb_qos), and CTL_FETCH_PIPE_ACTIVE is not written (Linux writes it from mdss 7 only).
 */
#define DPU_VIG1                0x7000u         /* vig1's pipe: the top block's 0x6000 */
#define DPU_LM0                 0x45000u        /* lm_0: 0x44000 */
#define TOP_CLK_FORCE_VIG1      0x2b4u          /* qcom,sde-sspp-clk-ctrl <0x2b4 0>, relative to the top block (DPU_TOP) */
#define DPU_CTL_FLUSH_VIG1      (1u << 1)
#define DPU_CTL_FLUSH_LM0       (1u << 6)
#define DPU_CTL_FLUSH_CTL       (1u << 17)      /* CTL_FLUSH_MASK_CTL: set with any mixer */
#define DPU_FLUSH_VIDEO         (DPU_FLUSH_VIG0 | DPU_CTL_FLUSH_VIG1 | DPU_CTL_FLUSH_LM0 | DPU_CTL_FLUSH_CTL)     /* 0x20043 */
#define CTL_LAYER_LM0           0x000u          /* CTL_LAYER(lm0) at ctl0 */
#define CTL_LAYER_BORDER        (1u << 24)      /* CTL_MIXER_BORDER_OUT */
#define CTL_LAYER_VIG1_FIELD    (7u << 3)       /* vig1 bits 5:3, vig0 bits 2:0 */
#define CTL_LAYER_VIDEO         (CTL_LAYER_BORDER | 4u << 3 | 5u)       /* vig1 at stage 2 (field 4), vig0 at stage 3 (field 5) */
#define LM_STAGE2               0x050u          /* blend op at +0, const alpha at +4 (LM_BLEND0_OP, LM_BLEND0_CONST_ALPHA) */
#define LM_STAGE3               0x068u
#define LM_BLEND_VIDEO_OP       0x100u          /* opaque: BG_ALPHA_BG_CONST, bg factor 0: vig1 replaces what is under it */
#define LM_BLEND_UI_OP          0x600u          /* FG_ALPHA_FG_CONST | BG_ALPHA_FG_PIXEL | BG_INV_ALPHA: out = fg + (1 - a) * bg */
#define LM_CONST_ALPHA_OPAQUE   0x00ff0000u     /* fg alpha 0xff (bits 23:16), bg 0 */
#define SRC_FORMAT_NV12         0x0192923fu     /* chroma 4:2:0 (3) << 23, pseudo-planar (2) << 19, bpc 8 in all, 2 elements, tight, YUV (bit 15) */
#define SRC_UNPACK_NV12         0x00000201u     /* element 0: C1 (Cb), element 1: C2 (Cr) (mdp_format.c NV12) */
#define SRC_OP_PE_OVERRIDE      0x80000000u
#define SCALER_OP_NV12          0x83035001u     /* enable, bilinear luma and chroma, YUV, non-DX, blend (dpu_hw_setup_scaler3) */
#define SCALER_OP_RGB_ALPHA     0xa0034401u     /* the surface with alpha: as above for RGB, plus alpha on (bit 10), bilinear alpha (bit 29) */
#define CSC10_OP_YUV            0x3u            /* VIG_CSC_10_EN | VIG_CSC_10_SRC_DATAFMT (dpu_hw_sspp.c) */
#define CSC_OP                  0x1a00u
#define CSC_MATRIX_FIRST        0x1a04u         /* the 10-bit block (CSC_10BIT_OFFSET 4), 17 words: matrix 5, clamps 6, biases 6 */
#define CSC_WORDS               17u
#define SSPP_SRC1_ADDR          0x018u         /* the chroma plane (SRC0 is the luma) */
#define SSPP_SRC_YSTRIDE1       0x028u
#define SSPP_SRC_UNPACK         0x034u
#define SSPP_SRC_OP_MODE        0x038u
#define DISPCC_MDP_CLK_CFG      0x20ccu         /* disp_cc_mdss_mdp_clk_src CFG (cmd_rcgr 0x20c8 + 4), dispcc-sdmmagpie.c (SM7150) */
#define DISPCC_PLL0_L           0x004u          /* disp_cc_pll0_out_main's L (PLL_L_REG: the PLL at the clock block's offset 0) */

/* dpu_csc10_YUV2RGB_601L, as the words at CSC_MATRIX_FIRST (S4.9 matrix: S15.16 >> 7 in each 16-bit half; clamps; biases) */
static const uint32_t csc10_601l[CSC_WORDS] = {
	0x00000254, 0x02540331, 0x1e601f37, 0x04090254, 0x00000000,       /* Y 1.164; R: Cr 1.596; G: Cb -0.392, Cr -0.813; B: Cb 2.017 */
	0x004003ac, 0x004003c0, 0x004003c0,                               /* pre clamps: Y 64..940, Cb and Cr 64..960 */
	0x000003ff, 0x000003ff, 0x000003ff,                               /* post clamps: 0..1023 */
	0x0000ffc0, 0x0000fe00, 0x0000fe00,                               /* pre biases: -64 (Y), -512 (Cb, Cr) at 10 bits */
	0x00000000, 0x00000000, 0x00000000,                               /* post biases */
};

/* the pipe's registers the video writes, relative to vig1: all of them are saved at open and put back when the video is left */
static const uint32_t video_regs[] = { 0x000, 0x008, 0x00c, 0x010, 0x014, 0x018, 0x024, 0x028, 0x030, 0x034, 0x038,
	0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
	0xa04, 0xa10, 0xa14, 0xa18, 0xa1c, 0xa20, 0xa40, 0xa44, 0xa48, 0xa90, 0xa94, 0xa98, 0xa9c,
	CSC_OP, 0x1a04, 0x1a08, 0x1a0c, 0x1a10, 0x1a14, 0x1a18, 0x1a1c, 0x1a20, 0x1a24, 0x1a28, 0x1a2c, 0x1a30, 0x1a34, 0x1a38,
	0x1a3c, 0x1a40, 0x1a44 };
#define VIDEO_WORDS (sizeof(video_regs) / sizeof(video_regs[0]))

/* What vig1 is given for a frame: the same struct as iokit/fb_video.h's fb_video_plan (the .cpp fills it in) */
struct fb_video_plan {
	uint32_t luma, chroma;
	uint32_t src_w, src_h;
	uint32_t dst_x, dst_y, dst_w, dst_h;
	uint32_t step[4];
};

static struct {
	bool open, on, pending;         /* open: the registers saved; on: vig1 shows a video; pending: the next flush carries vig1, mixer and control */
	uint32_t saved[VIDEO_WORDS];    /* vig1's, as the firmware left them */
	uint32_t lm[4], ctl;            /* lm0 stage 2 and 3 (op, const alpha), CTL_LAYER(lm0) */
	uint32_t shown;                 /* frames put on the pipe */
	uint32_t mdp_hz;                /* the MDP clock the firmware set, read at open (0: not known) */
} video;

/* (the interrupt of the panel's refresh, below: it wakes a flip's wait and sees the flush taken over) */
static bool te_on, te_given_up;
static uint64_t te_count;
static uint32_t te_wake_event;
static void (*scanout_latch_hook)(void);
static bool scanout_irq_wait;           /* the flip waits sleep on the refresh interrupt (fb_scanout_ring=2 only; else the 200 us poll as ever) */

static struct {
	bool open, on, broken;
	uint32_t pend;                          /* 0: the last flush has been taken over; else the number of the kick not seen taken yet */
	uint32_t mask;                          /* the CTL_FLUSH bits of the last kick: vig0 alone, or with the video's (DPU_FLUSH_VIDEO) */
	uint32_t seq;
	uint64_t kick_at;
	struct block mdp;
	uint32_t mode, saved[SCANOUT_REGS], panel_w, panel_h;
	uint32_t shown;                         /* frames put on the pipe */
	const char *why;                        /* the last refusal or failure, for the display driver's log */
} scanout;

/*
 * boot-arg fb_ubwc=1 (MiniIOSurface.cpp makes the surface compressed; iokit/fb_ubwc.h has the layout and the writes, which the
 * presenter gives to hakios_display_scanout_show): the registers a compressed frame changes that a linear one does not write, as the
 * firmware left them (saved at the first compressed frame), put back for the first linear frame after one, and at restore. The list is
 * fb_ubwc_saved_regs of iokit/fb_ubwc.h, in the same order (hakios_display_scanout_firmware reads OP_MODE as element 3, 0x34 is last);
 * SRC_FORMAT and SRC0/YSTRIDE0 are in scanout_regs already.
 */
static const uint32_t scanout_ubwc_regs[] = { 0x18, 0x1c, 0x28, 0x38, 0x44, 0x48, 0x34 };
#define SCANOUT_UBWC_REGS (sizeof(scanout_ubwc_regs) / sizeof(scanout_ubwc_regs[0]))
/*
 * UBWC_STATIC (0x144 from the MDP's base), the setting of the whole decoder. The sm7150's is a version 3 decoder (0x58 reads 0x30000001), which
 * sde_hw_reset_ubwc sets for UBWC 2.0 data to swizzle bit 0 (none), the bank bit less 13 at bit 4 (1) and the macrotile mode (none): its device
 * tree's values. The firmware leaves 0x1430, a UBWC 3.0 layout with another bank bit, and the decoder reported errors on our frames (run 174739).
 */
#define SM7150_UBWC_STATIC      0x10u
static struct {
	bool on;                        /* the compressed writes are on the pipe: the next linear frame, or the restore, puts the saved ones back */
	bool saved;                     /* regs hold the firmware's values (taken before the first compressed frame's writes) */
	uint32_t regs[SCANOUT_UBWC_REGS];
} scanout_ubwc;

/* stats of the flips, per 5 s line of the display driver (hakios_display_scanout_stats) */
static struct {
	uint64_t flips, by_irq, by_poll, lat_sum, lat_max, lat_n, irq_waits, irq_timeouts, drains, drain_ns, drain_max, misses, drain_spin_ns;
} scanout_stats;
static uint64_t te_last, te_period;      /* the latest refresh interrupt and the distance between them (below: te_handler) */

/* What the eye sees: when each flip was taken over by the panel (the refresh interrupt's time), and the distance between them. */
#define PACE_BUCKETS 64                         /* 1 ms each, the last takes all above */
static struct {
	uint64_t last, since, frames, sum, max, n;
	uint32_t bucket[PACE_BUCKETS];
} scanout_pace;

static void
scanout_put(uint32_t offset, uint32_t value)
{
	wr(scanout.mdp.base + DPU_VIG0 + offset, value);
}

static uint32_t
scanout_get(uint32_t offset)
{
	return rd(scanout.mdp.base + DPU_VIG0 + offset);
}

/*
 * (ring 2, boot-arg fb_kick=0 turns it off) Qualcomm's kickoff of a command-mode frame under autorefresh (sde_encoder_phys_cmd.c prepare_commit,
 * trigger_start; sde_hw_intf.c): with autorefresh on, the external TE is disconnected (INTF_TEAR_SYNC_CONFIG_VSYNC bit 20 off) and autorefresh
 * switched off (INTF_TEAR_AUTOREFRESH_CONFIG 0); then the INTF's write pointer (INTF_TEAR_LINE_COUNT) is waited on (scanout_drain) until no
 * transfer is going on (not between 1 and vdisplay-1). Qualcomm's prepare_commit polls it with udelay; its autorefresh-done interrupt marks
 * a kickoff's start, not its end, so there is no end-of-transfer interrupt here to wait for. The TE is connected again, the flush written, and the frame started by writing the autorefresh
 * config again (BIT31 | frame count) -- no CTL_START with autorefresh. A flush written while the panel's readout runs, or at its edge, is the
 * one the display misses.
 */
#define TE_INTF_SYNC_CONFIG     0x288u
#define TE_INTF_AUTOREFRESH     0x2b4u
#define TE_DRAIN_LIMIT_US       30000u
#define TE_DRAIN_GUARD_NS       300000u         /* the rest of a transfer is spun, not slept: a wake-up later than this, plus the estimate's error, makes the flush late */
#define TE_DRAIN_SPIN_US        20u
#define TE_DRAIN_POLL_US        200u            /* no refresh interrupt to measure the transfer by: poll, as scanout_wait does */
#define TE_DRAIN_TE_AGE_NS      25000000u       /* a refresh interrupt older than this says nothing about the transfer now */
#define TE_INTF_TEAR_LINE_COUNT 0x2b0u
static vm_offset_t te_intf;
static void scanout_kick(void);
static uint32_t scanout_kick_mode = 1;  /* boot-arg fb_kick */
static uint32_t scanout_drain_spin;     /* boot-arg fb_drain_spin=1 spins the drain as before, for comparison; default 0: the drain sleeps */
static bool scanout_kick_read;

/* cmdpanel.c: the dark screen's stop of the autorefresh (fb_dark): the per-frame restart below must not turn it on again */
extern void hakios_cmdpanel_lock(void);
extern void hakios_cmdpanel_unlock(void);
extern bool hakios_cmdpanel_is_dark(void);

/*
 * The screen dark (backlight.c: the panel may be asleep, the autorefresh stopped): no flip is written and none waited for. The panel takes
 * nothing over then, so a flush would stay unlatched and the presenter would time out on it (60 ms a frame, then "miss 11 of 10" and the
 * give-up). Frames are accepted at once instead (the registers are staged, nothing is flushed); the wake flushes the latest one.
 */
static volatile bool scanout_dark;
static void scanout_kick_ar(void);

void hakios_display_dark(bool dark, bool kick);
void
hakios_display_dark(bool dark, bool kick)
{
	hakios_cmdpanel_lock();
	if (dark) {
		__atomic_store_n(&scanout.pend, 0, __ATOMIC_SEQ_CST);   /* (a flush in flight is forgotten: nobody waits for it) */
	}
	scanout_dark = dark;
	hakios_cmdpanel_unlock();
	if (!dark && kick && scanout.open && scanout.on) {
		scanout_kick_ar();      /* the latest surface, staged while dark */
	}
}

extern int get_preemption_level(void);  /* osfmk/arm/cpu_data.h (as delay_for_interval's wait checks it) */

/*
 * Waits until no transfer to the panel runs (the line counter is 0 or vdisplay), for up to TE_DRAIN_LIMIT_US from `began`; returns the
 * time spun, in mach units. The transfer began at the refresh interrupt (te_handler: the panel's read starts there), so the lines done
 * since it give the time per line, and the lines left at that rate are the time left. Once a quarter of the lines are done the thread
 * sleeps that time less TE_DRAIN_GUARD_NS, at critical urgency (the default lets the kernel fire a timer up to 1 ms late, timer_call_slop,
 * which the guard does not cover), then spins the rest in steps, reading the counter each time; before
 * that it spins in steps, and with no fresh refresh interrupt it polls every 200 us. Every caller may sleep (the flip's own path, and
 * hakios_display_dark only with may_block); fb_drain_spin=1 spins all of it.
 */
static uint64_t
scanout_drain(uint32_t vdisplay, uint64_t began)
{
	uint64_t limit, guard, age, spun = 0;
	uint32_t line;

	nanoseconds_to_absolutetime((uint64_t)TE_DRAIN_LIMIT_US * NSEC_PER_USEC, &limit);
	nanoseconds_to_absolutetime(TE_DRAIN_GUARD_NS, &guard);
	nanoseconds_to_absolutetime(TE_DRAIN_TE_AGE_NS, &age);
	limit += began;
	while ((line = rd(te_intf + TE_INTF_TEAR_LINE_COUNT) & 0xffff) > 0 && line < vdisplay) {
		uint64_t now = mach_absolute_time(), last = __atomic_load_n(&te_last, __ATOMIC_SEQ_CST), left = 0;
		bool fresh;

		if (now >= limit) {
			break;
		}
		fresh = !scanout_drain_spin && te_on && !te_given_up && now - last < age;   /* (last is newer than now: wraps, not fresh) */
		/* (the start is the interrupt's, a little late: over the first quarter that error is multiplied by up to 3, so it spins there) */
		if (fresh && line * 4 >= vdisplay) {
			left = (uint64_t)(vdisplay - line) * (now - last) / line;
		}
		if (left > guard) {
			uint64_t rest = left - guard, ns;

			if (rest > limit - now) {
				rest = limit - now;
			}
			absolutetime_to_nanoseconds(rest, &ns);
			if (get_preemption_level() != 0 || !ml_get_interrupts_enabled()) {
				spin_us((uint32_t)(ns / NSEC_PER_USEC));   /* (as sleep_us: no sleeping with preemption or interrupts off) */
			} else {
				/* as _clock_delay_until_deadline_with_leeway, with critical urgency: no timer slop (timer_call_slop returns 0) */
				assert_wait_deadline_with_leeway((event_t)&te_last, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, now + rest, 0);
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else if (fresh || scanout_drain_spin) {
			spin_us(TE_DRAIN_SPIN_US);
			spun += mach_absolute_time() - now;
		} else {
			sleep_us(TE_DRAIN_POLL_US);
		}
	}
	return spun;
}

static void
scanout_kick_ar(void)
{
	uint32_t vdisplay = scanout.panel_h;
	bool ar, trigger;

	hakios_cmdpanel_lock();

	if (!scanout_kick_read) {
		scanout_kick_read = true;
		PE_parse_boot_argn("fb_kick", &scanout_kick_mode, sizeof(scanout_kick_mode));
		PE_parse_boot_argn("fb_drain_spin", &scanout_drain_spin, sizeof(scanout_drain_spin));
	}
	if (scanout_dark) {
		hakios_cmdpanel_unlock();
		return;
	}
	trigger = scanout_kick_mode != 0 && scanout_irq_wait && te_intf != 0 && !hakios_cmdpanel_is_dark();
	ar = trigger && (rd(te_intf + TE_INTF_AUTOREFRESH) & 0x80000000u);   /* (as Qualcomm's: the drain only if it is on) */
	if (ar) {
		uint64_t began = mach_absolute_time(), ns, spun_ns;
		uint32_t cfg = rd(te_intf + TE_INTF_SYNC_CONFIG);
		uint64_t spun;

		wr(te_intf + TE_INTF_SYNC_CONFIG, cfg & ~(1u << 20));   /* connect_te(false) */
		wr(te_intf + TE_INTF_AUTOREFRESH, 0);                   /* setup_autorefresh(0) */
		hakios_barrier();
		spun = scanout_drain(vdisplay, began);                  /* (a transfer is at most a frame: 17 ms) */
		wr(te_intf + TE_INTF_SYNC_CONFIG, cfg | (1u << 20));    /* connect_te(true) */
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		absolutetime_to_nanoseconds(spun, &spun_ns);
		scanout_stats.drains++;
		scanout_stats.drain_ns += ns;
		scanout_stats.drain_max = ns > scanout_stats.drain_max ? ns : scanout_stats.drain_max;
		scanout_stats.drain_spin_ns += spun_ns;
	}
	scanout_kick();
	if (trigger) {
		wr(te_intf + TE_INTF_AUTOREFRESH, 0x80000001u);         /* trigger_start: the autorefresh again, with the frame count */
		hakios_barrier();
	}
	hakios_cmdpanel_unlock();
}

/* ctl0's flush of vig0; the display takes it over at the next frame start and then clears the bit (scanout.pend: not seen yet) */
static void
scanout_kick(void)
{
	uint32_t n = ++scanout.seq ? scanout.seq : ++scanout.seq;

	hakios_barrier();
	scanout.kick_at = mach_absolute_time();
	/* (the video's pipes, mixer and control go with the flush that first carries them, and that which takes them away) */
	scanout.mask = video.on || video.pending ? DPU_FLUSH_VIDEO : DPU_FLUSH_VIG0;
	video.pending = false;
	wr(scanout.mdp.base + DPU_CTL0 + DPU_CTL_FLUSH, scanout.mask);
	__atomic_store_n(&scanout.pend, n, __ATOMIC_SEQ_CST);
	scanout_stats.flips++;
}

/* Is the last flush taken over? The one who sees it first (the refresh interrupt, or a poll) clears `pend`, counts how, and says how long it took. */
static bool
scanout_try_latch(bool by_irq)
{
	uint32_t p = __atomic_load_n(&scanout.pend, __ATOMIC_SEQ_CST);

	if (p == 0) {
		return true;
	}
	if (rd(scanout.mdp.base + DPU_CTL0 + DPU_CTL_FLUSH) & scanout.mask) {
		return false;
	}
	if (__atomic_compare_exchange_n(&scanout.pend, &p, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
		uint64_t ns, lat = mach_absolute_time() - scanout.kick_at;

		absolutetime_to_nanoseconds(lat, &ns);
		if (by_irq) {
			scanout_stats.by_irq++;
		} else {
			scanout_stats.by_poll++;
		}
		{
			uint64_t at = mach_absolute_time(), gap;

			if (scanout_pace.since == 0) {
				scanout_pace.since = at;
			}
			if (scanout_pace.last != 0) {
				absolutetime_to_nanoseconds(at - scanout_pace.last, &gap);
				scanout_pace.sum += gap;
				scanout_pace.n++;
				scanout_pace.max = gap > scanout_pace.max ? gap : scanout_pace.max;
				scanout_pace.bucket[gap / 1000000 < PACE_BUCKETS ? gap / 1000000 : PACE_BUCKETS - 1]++;
			}
			scanout_pace.last = at;
			scanout_pace.frames++;
		}
		scanout_stats.lat_sum += ns;
		scanout_stats.lat_n++;
		scanout_stats.lat_max = ns > scanout_stats.lat_max ? ns : scanout_stats.lat_max;
		return true;
	}
	return __atomic_load_n(&scanout.pend, __ATOMIC_SEQ_CST) == 0;
}

static bool
scanout_latched(void)
{
	return scanout_try_latch(false);
}

/*
 * the wait for the display to take the last flush over: false: it did not in 60 ms. With the refresh interrupt running the thread sleeps
 * until one comes (the flush is taken over about at a refresh's start) and looks at once, for up to half a millisecond more; none within
 * 20 ms and it polls every 200 us as before.
 */
static bool
scanout_wait(bool may_sleep)
{
	if (scanout_dark) {
		__atomic_store_n(&scanout.pend, 0, __ATOMIC_SEQ_CST);
		return true;
	}
	if (scanout_latched()) {
		return true;
	}
	if (!may_sleep) {
		for (int i = 0; i < 300000; i++) {
			if (scanout_latched()) {
				return true;
			}
		}
		return false;
	}
	uint64_t until = mach_absolute_time() + 0, now;
	uint64_t limit;

	nanoseconds_to_absolutetime(60 * NSEC_PER_MSEC, &limit);
	until += limit;
	while ((now = mach_absolute_time()) < until) {
		if (te_on && !te_given_up && scanout_irq_wait) {
			uint64_t before = __atomic_load_n(&te_count, __ATOMIC_SEQ_CST);

			scanout_stats.irq_waits++;
			assert_wait_timeout((event_t)&te_wake_event, THREAD_UNINT, 20000, NSEC_PER_USEC);
			if (scanout_latched()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				return true;
			}
			thread_block(THREAD_CONTINUE_NULL);
			if (__atomic_load_n(&te_count, __ATOMIC_SEQ_CST) == before) {
				scanout_stats.irq_timeouts++;           /* (no refresh interrupt in 20 ms: poll below) */
			} else {
				for (unsigned i = 0; i < 25; i++) {
					if (scanout_try_latch(true)) {
						return true;
					}
					spin_us(20);
				}
				continue;
			}
		}
		if (scanout_latched()) {
			return true;
		}
		sleep_us(200);
	}
	if (scanout_latched()) {
		return true;
	}
	scanout_stats.misses++;
	return false;
}

static bool
scanout_flush(bool may_sleep)
{
	if (scanout_dark) {
		return true;
	}
	scanout_kick();
	return scanout_wait(may_sleep);
}

/* vig1 and the mixer's and control's video registers (see DPU_VIG1): written and read with the pipe's clock forced on, as scanout_qos_program does */
static void video_put(uint32_t offset, uint32_t value) { wr(scanout.mdp.base + DPU_VIG1 + offset, value); }
static uint32_t video_get(uint32_t offset) { return rd(scanout.mdp.base + DPU_VIG1 + offset); }
static uint32_t
video_saved(uint32_t offset)            /* what was saved for a register of video_regs (0 for any other) */
{
	for (unsigned i = 0; i < VIDEO_WORDS; i++) {
		if (video_regs[i] == offset) {
			return video.saved[i];
		}
	}
	return 0;
}

static uint32_t
video_clock_on(void)
{
	uint32_t force = rd(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG1);

	wr(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG1, force | 1u);
	hakios_barrier();
	return force;
}

static void
video_clock_back(uint32_t force)
{
	hakios_barrier();
	if (!(force & 1u)) {
		wr(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG1, force);
	}
}

/* the video left: vig1, the two blends and CTL_LAYER back as the firmware left them; the flush that takes it away carries them (scanout_kick) */
static void
video_restore(void)
{
	uint32_t force = video_clock_on();

	for (unsigned i = 0; i < VIDEO_WORDS; i++) {
		video_put(video_regs[i], video.saved[i]);
	}
	video_clock_back(force);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE2, video.lm[0]);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE2 + 4, video.lm[1]);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE3, video.lm[2]);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE3 + 4, video.lm[3]);
	wr(scanout.mdp.base + DPU_CTL0 + CTL_LAYER_LM0, video.ctl);
	video.pending = true;
	hakios_barrier();
	video.on = false;
}

/* Has the display taken the last flush over (the surface before it is not fetched any more)? Does not wait. */
/* How many refresh interrupts so far, and whether they are coming (the display driver releases a surface one refresh after its successor latched). */
uint64_t hakios_display_te_irqs(void);
uint64_t
hakios_display_te_irqs(void)
{
	return te_on && !te_given_up ? __atomic_load_n(&te_count, __ATOMIC_SEQ_CST) : 0;
}

/* Read and reset: frames taken over by the panel and the span (ns) they came in, the intervals between them: sum, count, 99th percentile and largest (ns). */
void hakios_display_panel_pacing(uint64_t out[6]);
void
hakios_display_panel_pacing(uint64_t out[6])
{
	uint64_t at = mach_absolute_time(), span, seen = 0, p99 = 0;

	absolutetime_to_nanoseconds(scanout_pace.since != 0 ? at - scanout_pace.since : 0, &span);
	for (unsigned i = 0; i < PACE_BUCKETS; i++) {
		seen += scanout_pace.bucket[i];
		if (scanout_pace.n != 0 && seen * 100 >= scanout_pace.n * 99) {
			p99 = (uint64_t)(i + 1) * 1000000;      /* (the bucket's upper edge) */
			break;
		}
	}
	out[0] = scanout_pace.frames;
	out[1] = span;
	out[2] = scanout_pace.sum;
	out[3] = scanout_pace.n;
	out[4] = p99 > scanout_pace.max ? scanout_pace.max : p99;
	out[5] = scanout_pace.max;
	memset(&scanout_pace, 0, sizeof(scanout_pace));
	scanout_pace.last = 0;
	scanout_pace.since = at;
}

/* Why the last show failed (a string), and the permission to try again: a miss is not for good unless the display driver says so. */
const char *hakios_display_scanout_why(void);
void hakios_display_scanout_rearm(void);
const char *
hakios_display_scanout_why(void)
{
	return scanout.why != NULL ? scanout.why : "unknown";
}

void
hakios_display_scanout_rearm(void)
{
	scanout.broken = false;
}

void hakios_display_scanout_irq_wait(bool on);
void
hakios_display_scanout_irq_wait(bool on)
{
	scanout_irq_wait = on;
}

/* The display driver's call when the refresh interrupt has seen the last flip taken over (interrupt context: wake a thread, nothing more). */
void hakios_display_scanout_on_latch(void (*hook)(void));
void
hakios_display_scanout_on_latch(void (*hook)(void))
{
	scanout_latch_hook = hook;
}

/* Read and reset: flips, taken over seen by the interrupt / by a poll, the latch's latency (kick to seen, ns) sum, max and count, waits on the interrupt, ones that timed out, the drains' spun time (ns, out[12]). */
void hakios_display_scanout_stats(uint64_t out[13]);
void
hakios_display_scanout_stats(uint64_t out[13])
{
	out[0] = scanout_stats.flips;
	out[1] = scanout_stats.by_irq;
	out[2] = scanout_stats.by_poll;
	out[3] = scanout_stats.lat_sum;
	out[4] = scanout_stats.lat_max;
	out[5] = scanout_stats.lat_n;
	out[6] = scanout_stats.irq_waits;
	out[7] = scanout_stats.irq_timeouts;
	out[8] = scanout_stats.drains;
	out[9] = scanout_stats.drain_ns;
	out[10] = scanout_stats.drain_max;
	out[11] = scanout_stats.misses;
	out[12] = scanout_stats.drain_spin_ns;
	memset(&scanout_stats, 0, sizeof(scanout_stats));
}

bool
hakios_display_scanout_latched(void)
{
	return !scanout.open || scanout_latched();
}

/* ... and the same, waiting for it (up to 60 ms) */
bool
hakios_display_scanout_settle(void)
{
	bool ok = !scanout.open || scanout_wait(true);

	if (!ok) {
		scanout.why = "the flip before it was not taken over in 60 ms";
	}
	return ok;
}

/* The firmware's picture again (and the scaler off): what the loader draws over. */
static void
scanout_restore(bool may_sleep)
{
	if (!scanout.open || (!scanout.on && !video.on)) {
		return;
	}
	scanout_dark = false;                   /* (the firmware's picture goes back for real: the loader, or a give-up) */
	scanout_wait(may_sleep);                /* (a flip in flight lands first) */
	if (scanout.on) {
		for (unsigned i = 0; i < SCANOUT_REGS; i++) {
			scanout_put(scanout_regs[i], scanout.saved[i]);
		}
	}
	if (scanout_ubwc.on) {                  /* (the compressed frame's registers: the firmware's again before the flush below) */
		for (unsigned i = 0; i < SCANOUT_UBWC_REGS; i++) {
			scanout_put(scanout_ubwc_regs[i], scanout_ubwc.regs[i]);
		}
		scanout_ubwc.on = false;
	}
	if (video.on) {
		video_restore();                /* (its flush is the one below: DPU_FLUSH_VIDEO) */
	}
	scanout.on = false;
	if (!scanout_flush(may_sleep)) {
		printf("adreno: scanout: the display did not take the firmware's picture back in time\n");
	} else if (!may_sleep) {
		printf("adreno: scanout: the display shows the firmware's picture again\n");
	}
}

void
hakios_display_scanout_restore(void)
{
	scanout_restore(true);
}

/* On the way back to the loader (interrupts off, nothing sleeps): hakios_adreno_quiesce() */
void
hakios_display_scanout_quiesce(void)
{
	scanout_restore(false);
}

/*
 * Whether vig0 is as the firmware left it for a panel of this size and row length, and the registers are ours to write.
 * `mode` 1 or 2 (see above). Once, true or false.
 */
bool
hakios_display_scanout_open(uint32_t mode, uint32_t panel_w, uint32_t panel_h, uint32_t row_bytes)
{
	const struct hakios_board *board = hakios_board();
	uint32_t size = panel_h << 16 | panel_w;

	if (scanout.open || scanout.broken) {
		return scanout.open;
	}
	scanout.broken = true;
	if (!display_block_up() || board->display.intf < DPU_SDE_OFF) {
		return false;                   /* (the clocks and the registers: scan_start has them, and the layout is the board's) */
	}
	if (rd(dispcc.base + DISPCC_MDSS_MDP_CBCR) & CBCR_OFF) {
		printf("adreno: scanout: the display block's own clock is off\n");
		return false;
	}
	scanout.mdp = (struct block){ "mdp", board->display.intf - DPU_SDE_OFF, DPU_SIZE };
	need(&scanout.mdp);
	if (scanout.mdp.base == 0) {
		return false;
	}
	if (scanout_get(SSPP_SRC_SIZE) != size || scanout_get(SSPP_OUT_SIZE) != size || scanout_get(SSPP_OUT_XY) != 0 ||
	    scanout_get(SSPP_SRC0_ADDR) != DPU_FB_BASE || scanout_get(SSPP_SRC_YSTRIDE0) != row_bytes ||
	    rd(scanout.mdp.base + DPU_CTL0) == 0) {
		printf("adreno: scanout: vig0 is not as the probe saw it (src %#x out %#x at %#x addr %#x stride %u, ctl0 layer %#x): "
		    "nothing is written\n", scanout_get(SSPP_SRC_SIZE), scanout_get(SSPP_OUT_SIZE), scanout_get(SSPP_OUT_XY),
		    scanout_get(SSPP_SRC0_ADDR), scanout_get(SSPP_SRC_YSTRIDE0), rd(scanout.mdp.base + DPU_CTL0));
		return false;
	}
	for (unsigned i = 0; i < SCANOUT_REGS; i++) {
		scanout.saved[i] = scanout_get(scanout_regs[i]);
	}
	scanout.mode = mode;
	scanout.panel_w = panel_w;
	scanout.panel_h = panel_h;
	scanout.open = true;
	scanout.broken = false;
	printf("adreno: scanout: vig0 is the firmware's (1080x2340 from %#x, format %#x): mode %u\n", DPU_FB_BASE,
	    scanout.saved[7], mode);
	return true;
}

/* Memory the display may fetch from: below 4 GB (the pipe's address has 32 bits) and mapped to itself by the display's SMMU context */
bool
hakios_display_scanout_reaches(uint64_t phys, uint64_t length)
{
	return phys != 0 && length != 0 && phys + length <= 0x100000000ull && dpu_identity(phys, length);
}

/*
 * Display fetch QoS (boot-arg fb_qos=0 turns it off): what Qualcomm programs for a linear real-time plane, which this driver never did --
 * the pipe kept the splash's creq/danger/safe values while it now fetches another (scaled, zero-copy) surface. The values are
 * sdmmagpie's (sdmmagpie-sde.dtsi: qos-lut-linear <0 0x00112222 0x22223357>, danger-lut[linear] 0xf, safe-lut-linear <0 0xfff8>,
 * cdp-setting <1 1> (RT read enable), vbif-qos-rt-remap <3 3 4 4 5 5 6 6>); the registers are sde_hw_sspp.c's (SSPP_DANGER_LUT 0x60,
 * SAFE_LUT 0x64, QOS_CTRL 0x6c, CREQ_LUT_0/1 0x74/0x78 (QOS_8LVL: vbif_qos_nlvl 8 for 5.2.0), CDP_CNTL 0x134) and sde_hw_vbif.c's
 * (set_qos_remap: RP_REMAP 0x550 and LVL_REMAP 0x590, + 8 * level, + 4 for xin >= 8, nibble xin & 7; vig0's xin is 0). As sde_plane.c
 * (_sde_plane_set_qos_lut, _set_danger_lut, _set_qos_ctrl(true, PANIC_CTRL), _set_qos_remap) and sde_vbif_set_qos_remap, which forces
 * the pipe's clock on (top 0x2ac bit 0: qcom,sde-sspp-clk-ctrl for vig0) around the VBIF writes. Vblank qos is left off (as
 * sde_plane.c's amortize path does). Again when the source's size or format changes.
 */
#define SSPP_DANGER_LUT         0x060u
#define SSPP_SAFE_LUT           0x064u
#define SSPP_QOS_CTRL           0x06cu
#define SSPP_CREQ_LUT_0         0x074u
#define SSPP_CREQ_LUT_1         0x078u
#define SSPP_CDP_CNTL           0x134u
#define QOS_CREQ_LINEAR_LO      0x22223357u
#define QOS_CREQ_LINEAR_HI      0x00112222u
#define QOS_DANGER_LINEAR       0x0000000fu
#define QOS_SAFE_LINEAR         0x0000fff8u
#define QOS_CTRL_DANGER_SAFE_EN 1u
#define QOS_CDP_ENABLE          (1u << 0)
#define QOS_CDP_PRELOAD_64      (1u << 3)       /* sde_plane.c passes SDE_WB_CDP_PRELOAD_AHEAD_64; sde_hw_sspp.c's setup_cdp sets bit 3 for it */
#define DPU_VBIF                0xb0000u        /* vbif_phys 0x0aeb0000 minus mdp_phys 0x0ae00000 */
#define DPU_VBIF_LEN            0x2008u
#define VBIF_RP_REMAP_000       0x550u
#define VBIF_LVL_REMAP_000      0x590u
#define TOP_CLK_FORCE_VIG0      0x2acu          /* qcom,sde-sspp-clk-ctrl <0x2ac 0>: relative to the top block (DPU_TOP) */
#define QOS_VIG0_XIN            0u              /* qcom,sde-sspp-xin-id[0] */
static const uint8_t qos_rt_remap[8] = { 3, 3, 4, 4, 5, 5, 6, 6 };     /* qcom,sde-vbif-qos-rt-remap */
static struct block scanout_vbif;
static uint32_t scanout_qos_mode = 0,  /* off by default: with sdmmagpie-sde.dtsi values the user saw garbage on screen (2026-11-27); fb_qos=1 */ scanout_qos_size, scanout_qos_format;     /* boot-arg fb_qos; what it was programmed for */
static bool scanout_qos_read, scanout_qos_done;

static uint32_t
scanout_vbif_remap(uint32_t reg_base)      /* vig0's nibble at each of the 8 levels, packed one nibble a level */
{
	uint32_t packed = 0;

	for (uint32_t level = 0; level < 8; level++) {
		uint32_t at = reg_base + level * 8 + ((QOS_VIG0_XIN & 8) >> 3) * 4;

		packed |= ((rd(scanout_vbif.base + at) >> ((QOS_VIG0_XIN & 7) * 4)) & 0x7u) << (level * 4);
	}
	return packed;
}

static void
scanout_qos_program(uint32_t size, uint32_t format)
{
	uint32_t before[6], after[6], rp_before, rp_after, force, shift = (QOS_VIG0_XIN & 7) * 4;
	static const uint32_t regs[6] = { SSPP_CREQ_LUT_0, SSPP_CREQ_LUT_1, SSPP_DANGER_LUT, SSPP_SAFE_LUT, SSPP_QOS_CTRL, SSPP_CDP_CNTL };

	if (!scanout_qos_read) {
		scanout_qos_read = true;
		PE_parse_boot_argn("fb_qos", &scanout_qos_mode, sizeof(scanout_qos_mode));
	}
	if (scanout_qos_mode == 0 || (scanout_qos_done && size == scanout_qos_size && format == scanout_qos_format)) {
		return;
	}
	scanout_qos_size = size;
	scanout_qos_format = format;
	scanout_qos_done = true;
	scanout_vbif.name = "vbif";
	scanout_vbif.phys = scanout.mdp.phys + DPU_VBIF;
	scanout_vbif.size = DPU_VBIF_LEN;
	need(&scanout_vbif);
	if (scanout_vbif.base == 0) {
		return;
	}
	for (unsigned i = 0; i < 6; i++) {
		before[i] = scanout_get(regs[i]);
	}
	rp_before = scanout_vbif_remap(VBIF_RP_REMAP_000);
	scanout_put(SSPP_CREQ_LUT_0, QOS_CREQ_LINEAR_LO);
	scanout_put(SSPP_CREQ_LUT_1, QOS_CREQ_LINEAR_HI);
	scanout_put(SSPP_DANGER_LUT, QOS_DANGER_LINEAR);
	scanout_put(SSPP_SAFE_LUT, QOS_SAFE_LINEAR);
	scanout_put(SSPP_QOS_CTRL, QOS_CTRL_DANGER_SAFE_EN);
	scanout_put(SSPP_CDP_CNTL, QOS_CDP_ENABLE | QOS_CDP_PRELOAD_64);
	/* (sde_vbif_set_qos_remap: the pipe's clock forced on while the VBIF is written, and as it was after) */
	force = rd(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG0);
	wr(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG0, force | 1u);
	hakios_barrier();
	for (uint32_t level = 0; level < 8; level++) {
		uint32_t at = level * 8 + ((QOS_VIG0_XIN & 8) >> 3) * 4, mask = 0x7u << shift, value;

		value = (rd(scanout_vbif.base + VBIF_RP_REMAP_000 + at) & ~mask) | ((uint32_t)qos_rt_remap[level] << shift);
		wr(scanout_vbif.base + VBIF_RP_REMAP_000 + at, value);
		value = (rd(scanout_vbif.base + VBIF_LVL_REMAP_000 + at) & ~mask) | ((uint32_t)qos_rt_remap[level] << shift);
		wr(scanout_vbif.base + VBIF_LVL_REMAP_000 + at, value);
	}
	hakios_barrier();
	if (!(force & 1u)) {
		wr(scanout.mdp.base + DPU_TOP + TOP_CLK_FORCE_VIG0, force);
	}
	for (unsigned i = 0; i < 6; i++) {
		after[i] = scanout_get(regs[i]);
	}
	rp_after = scanout_vbif_remap(VBIF_RP_REMAP_000);
	printf("adreno: scanout: qos for %ux%u format %#x: creq %08x%08x -> %08x%08x danger %#x -> %#x safe %#x -> %#x ctrl %#x -> %#x cdp %#x -> %#x "
	    "vbif remap (a nibble a level) %08x -> %08x\n", size & 0xffff, size >> 16, format, before[1], before[0], after[1], after[0],
	    before[2], after[2], before[3], after[3], before[4], after[4], before[5], after[5], rp_before, rp_after);
}

/*
 * The surface at `phys` (width x height, `stride` bytes a row, 4 bytes a pixel) becomes vig0's picture, to be on the panel at the
 * next frame; waits for that. False: the display did not take it (the firmware's picture is put back, and nothing more is shown
 * this way).
 */
bool
hakios_display_scanout_show(uint32_t phys, uint32_t stride, uint32_t width, uint32_t height, bool wait, const uint32_t *ubwc, unsigned nubwc)
{
	uint32_t size = height << 16 | width, out = scanout.mode == 2 ? (scanout.panel_h << 16 | scanout.panel_w) : size;
	bool first = !scanout.on;

	if (!scanout.open || scanout.broken || (phys & 0xf) || (stride & 0xf)) {
		scanout.why = !scanout.open ? "scan-out not open" : scanout.broken ? "scan-out marked broken" : "surface or stride not 16-byte aligned";
		return false;
	}
	if (!scanout_wait(true)) {
		scanout.why = "the flip before this frame was not taken over in 60 ms";
		printf("adreno: scanout: the flip before frame %u was not taken in 60 ms\n", scanout.shown);
		scanout.broken = true;
		hakios_display_scanout_restore();
		return false;
	}
	scanout.on = true;
	scanout_put(SSPP_SRC_SIZE, size);
	scanout_put(SSPP_SRC_IMG_SIZE, size);
	scanout_put(SSPP_SRC_XY, 0);
	scanout_put(SSPP_OUT_SIZE, out);
	scanout_put(SSPP_OUT_XY, 0);
	scanout_put(SSPP_SRC0_ADDR, phys);
	scanout_put(SSPP_SRC_YSTRIDE0, stride);
	/* (the surface's alpha is not the display's business, unless the video is under it: then vig0 blends it by its alpha) */
	scanout_put(SSPP_SRC_FORMAT, video.on ? scanout.saved[7] : scanout.saved[7] & ~SRC_FORMAT_ALPHA);
	/*
	 * A compressed frame (nubwc pairs of offset, value, from fb_ubwc_plan): the saved registers are taken first, then the frame's are
	 * written over the linear ones; a linear frame after one puts the saved ones back. The flush below latches them with the frame.
	 */
	if (nubwc != 0) {
		if (!scanout_ubwc.saved) {
			for (unsigned i = 0; i < SCANOUT_UBWC_REGS; i++) {
				scanout_ubwc.regs[i] = scanout_get(scanout_ubwc_regs[i]);
			}
			scanout_ubwc.saved = true;
		}
		/* (on before the writes: a panic between them must still put the saved registers back, scanout_restore) */
		scanout_ubwc.on = true;
		for (unsigned i = 0; i < nubwc; i++) {
			uint32_t value = ubwc[2 * i + 1];

			if (ubwc[2 * i] == SSPP_SRC_FORMAT && !video.on) {
				value &= ~SRC_FORMAT_ALPHA;     /* (as the linear write above: the surface's alpha is not the display's business) */
			}
			scanout_put(ubwc[2 * i], value);
		}
		/* (compared with each frame: the display may have lost its power since the last one) */
		uint32_t was = rd(scanout.mdp.base + 0x144u);

		if (was != SM7150_UBWC_STATIC) {
			wr(scanout.mdp.base + 0x144u, SM7150_UBWC_STATIC);
		}
		/* fb_ubwc's log: the decoder's version (0x58) and setting as found, then the pipe's errors (SSPP_UBWC_ERROR_STATUS, 0x138) since the
		 * last look, cleared as sde does (bit 31). The firmware's values are the saved ones: 0x34 is element 6, 0x38 3, 0x44 4, 0x48 5. */
		static uint32_t ubwcFrames;

		if (++ubwcFrames == 1) {
			printf("adreno: fb_ubwc: compressed frame 1: UBWC_DEC_VERSION %#x, UBWC_STATIC was %#x, now %#x; firmware's 0x34 %#x, "
			    "0x38 %#x, 0x44 %#x, 0x48 %#x\n", rd(scanout.mdp.base + 0x58u), was, rd(scanout.mdp.base + 0x144u),
			    scanout_ubwc.regs[6], scanout_ubwc.regs[3], scanout_ubwc.regs[4], scanout_ubwc.regs[5]);
			scanout_put(0x138u, 1u << 31);
		} else if (ubwcFrames == 8 || ubwcFrames % 256 == 0) {
			printf("adreno: fb_ubwc: compressed frame %u: SSPP_UBWC_ERROR %#x\n", ubwcFrames, scanout_get(0x138u));
			scanout_put(0x138u, 1u << 31);
		}
	} else if (scanout_ubwc.on) {
		for (unsigned i = 0; i < SCANOUT_UBWC_REGS; i++) {
			scanout_put(scanout_ubwc_regs[i], scanout_ubwc.regs[i]);
		}
		scanout_ubwc.on = false;
	}
	scanout_put(SSPP_REQ_PIXELS_C0, size);
	scanout_put(SSPP_REQ_PIXELS_C12, size);
	scanout_put(SSPP_REQ_PIXELS_C3, size);
	if (scanout.mode == 2) {
		uint32_t h = (uint32_t)(((uint64_t)width << 21) / scanout.panel_w), v = (uint32_t)(((uint64_t)height << 21) / scanout.panel_h);

		/*
		 * As Linux's DPU programs a QSEED3 (dpu_hw_util.c dpu_hw_setup_scaler3, dpu_plane.c _dpu_plane_setup_scaler3) for an
		 * RGB surface: the steps, the preload, the sizes in and out, the initial phases, then the mode -- bilinear, which
		 * needs no coefficient tables (the edge-directed filter the mode's reset value picks reads tables nobody loaded:
		 * a black screen, 25 November), not 10-bit (bit 14), blended (bit 31). With only the steps and bit 0 the scaler had
		 * no source size and gave nothing.
		 */
		const uint32_t src_size = (width & 0x1ffffu) | (height & 0x1ffffu) << 16;
		const uint32_t dst_size = (scanout.panel_w & 0x1ffffu) | (scanout.panel_h & 0x1ffffu) << 16;

		scanout_put(DPU_QSEED + QSEED_STEP(0), h);
		scanout_put(DPU_QSEED + QSEED_STEP(1), v);
		scanout_put(DPU_QSEED + QSEED_STEP(2), h);
		scanout_put(DPU_QSEED + QSEED_STEP(3), v);
		scanout_put(DPU_QSEED + QSEED_PRELOAD, 4u | 3u << 8 | 4u << 16 | 3u << 24);
		scanout_put(DPU_QSEED + QSEED_SRC_SIZE_Y_RGB_A, src_size);
		scanout_put(DPU_QSEED + QSEED_SRC_SIZE_UV, src_size);
		scanout_put(DPU_QSEED + QSEED_DST_SIZE, dst_size);
		for (uint32_t i = 0; i < 4; i++) {
			scanout_put(DPU_QSEED + QSEED_PHASE_INIT_Y_H + 4 * i, 0);
		}
		scanout_put(DPU_QSEED + QSEED_OP_MODE, video.on ? SCALER_OP_RGB_ALPHA : 1u | 3u << 16 | 1u << 14 | 1u << 31);
	} else {
		scanout_put(DPU_QSEED + QSEED_OP_MODE, scanout.saved[11] & ~1u);
	}
	scanout_qos_program(size, scanout.saved[7] & ~SRC_FORMAT_ALPHA);
	bool taken = true;

	if (wait) {
		taken = scanout_flush(true);
	} else {
		scanout_kick_ar();
	}
	if (!taken) {
		scanout.why = "this flip was not taken over in 60 ms";
		printf("adreno: scanout: the display did not take frame %u (surface at %#x) in 60 ms: the firmware's picture goes back\n",
		    scanout.shown, phys);
		scanout.broken = true;
		hakios_display_scanout_restore();
		return false;
	}
	if (first || scanout.shown < 3) {
		printf("adreno: scanout: frame %u: vig0 reads %ux%u from %#x stride %u to %ux%u (src %#x addr %#x stride %u format %#x scaler "
		    "op %#x steps %#x %#x)\n", scanout.shown, width, height, phys, stride, out & 0xffff, out >> 16,
		    scanout_get(SSPP_SRC_SIZE), scanout_get(SSPP_SRC0_ADDR), scanout_get(SSPP_SRC_YSTRIDE0), scanout_get(SSPP_SRC_FORMAT),
		    scanout_get(DPU_QSEED + QSEED_OP_MODE), scanout_get(DPU_QSEED + QSEED_STEP(0)), scanout_get(DPU_QSEED + QSEED_STEP(1)));
		if (scanout.mode == 2 && scanout.shown == 0) {
			for (uint32_t at = 0; at < QSEED_WORDS * 4; at += 16) {
				printf("adreno: scanout: scaler +%02x: %08x %08x %08x %08x\n", at, scanout_get(DPU_QSEED + at),
				    scanout_get(DPU_QSEED + at + 4), scanout_get(DPU_QSEED + at + 8), scanout_get(DPU_QSEED + at + 12));
			}
		}
	}
	scanout.shown++;
	return true;
}

/*
 * The pipe's SRC_FORMAT and SRC_OP_MODE as the firmware left them, for fb_ubwc_plan (iokit/fb_ubwc.h): the format as taken at open, the op
 * mode read now unless a compressed frame is on the pipe (then the one saved before it). Read only.
 */
void
hakios_display_scanout_firmware(uint32_t *format, uint32_t *opmode)
{
	*format = scanout.saved[7];
	*opmode = scanout_ubwc.on ? scanout_ubwc.regs[3] : scanout_get(SSPP_SRC_OP_MODE);
}

/*
 * The MDP clock as the firmware set it, in Hz, read only (0: not known). Linux's clk_rcg2 (calc_rate: parent * 2 / (div + 1), where the
 * source is CFG bits 10:8 through dispcc-sdmmagpie.c's disp_cc_parent_map_3: 0 the 19.2 MHz crystal, 1 disp_cc_pll0_out_main, 4 gpll0
 * at 600 MHz) and the PLL at 19.2 MHz * L (clk-alpha-pll; its alpha is taken as 0: shortcut: the alpha of the PLL is ignored, upgrade if
 * the rate printed is not the one measured). L must give 500 MHz to 1 GHz (the vendor sets 860 MHz), else not known.
 */
static uint32_t
mdp_clock_hz(void)
{
	uint32_t cfg = rd(dispcc.base + DISPCC_MDP_CLK_CFG), src = (cfg >> 8) & 7, div = cfg & 0x1fu, parent = 0, l = 0;

	if (src == 0) {
		parent = 19200000;
	} else if (src == 1) {
		l = rd(dispcc.base + DISPCC_PLL0_L) & 0x3ffu;
		parent = l >= 26 && l <= 52 ? 19200000 * l : 0;
	} else if (src == 4) {
		parent = 600000000;
	}
	if (parent == 0) {
		return 0;
	}
	return div != 0 ? (uint32_t) ((uint64_t) parent * 2 / (div + 1)) : parent;
}

/* the MDP clock at open (mdp_clock_hz); fb_video_pipe's gate in MiniIOMobileFramebuffer.cpp refuses a scale the clock cannot draw */
uint32_t hakios_display_video_mdp_hz(void);
uint32_t
hakios_display_video_mdp_hz(void)
{
	return video.open ? video.mdp_hz : 0;
}

/*
 * fb_video_pipe=1: vig1, mixer 0's stages 2 and 3 and CTL_LAYER(lm0) are saved as the firmware left them, once. False (and nothing
 * saved): scan-out is not open at mode 2, or the firmware has vig1 in its mixer already.
 */
bool hakios_display_video_open(void);
bool
hakios_display_video_open(void)
{
	uint32_t force, layer;

	if (video.open) {
		return true;
	}
	if (!scanout.open || scanout.mode != 2 || scanout.broken) {
		return false;
	}
	layer = rd(scanout.mdp.base + DPU_CTL0 + CTL_LAYER_LM0);
	if (layer & CTL_LAYER_VIG1_FIELD) {
		printf("adreno: video: the firmware has vig1 in its mixer (ctl0 layer %#x): the video layer is not taken\n", layer);
		return false;
	}
	force = video_clock_on();
	for (unsigned i = 0; i < VIDEO_WORDS; i++) {
		video.saved[i] = video_get(video_regs[i]);
	}
	video_clock_back(force);
	video.lm[0] = rd(scanout.mdp.base + DPU_LM0 + LM_STAGE2);
	video.lm[1] = rd(scanout.mdp.base + DPU_LM0 + LM_STAGE2 + 4);
	video.lm[2] = rd(scanout.mdp.base + DPU_LM0 + LM_STAGE3);
	video.lm[3] = rd(scanout.mdp.base + DPU_LM0 + LM_STAGE3 + 4);
	video.ctl = layer;
	video.mdp_hz = mdp_clock_hz();
	video.open = true;
	printf("adreno: video: vig1 as the firmware left it: src %#x out %#x format %#x csc %#x scaler %#x; lm0 stage 2 blend %#x %#x, "
	    "stage 3 %#x %#x; ctl0 layer %#x\n", video_saved(SSPP_SRC_SIZE), video_saved(SSPP_OUT_SIZE), video_saved(SSPP_SRC_FORMAT),
	    video_saved(CSC_OP), video_saved(DPU_QSEED + QSEED_OP_MODE), video.lm[0], video.lm[1], video.lm[2], video.lm[3], video.ctl);
	printf("adreno: video: the MDP clock is %u Hz (disp_cc_mdss_mdp_clk_src CFG %#x; 0: not known)\n", video.mdp_hz,
	    rd(dispcc.base + DISPCC_MDP_CLK_CFG));
	return true;
}

/*
 * fb_video_pipe=1, one frame's video: `p` (the slot's planes, the part copied, its place on the panel and the scaler's steps) is put on
 * vig1 under the surface of the frame, and the next flush takes it over with the surface (hakios_display_scanout_show: the caller calls this
 * first, once the flip before has latched). p NULL: the video is left (the next flush takes the firmware's registers back). False, and nothing
 * written: scan-out is not open at mode 2, or it is marked broken, or the video was not saved.
 */
bool hakios_display_video_stage(const struct fb_video_plan * p);
bool
hakios_display_video_stage(const struct fb_video_plan * p)
{
	uint32_t force, w, h, dst_w, dst_h;

	if (p == NULL) {
		if (video.on) {
			video_restore();
		}
		return true;
	}
	if (!video.open || !scanout.open || scanout.mode != 2 || scanout.broken) {
		return false;
	}
	w = p->src_w;
	h = p->src_h;
	dst_w = p->dst_w;
	dst_h = p->dst_h;
	force = video_clock_on();
	video_put(SSPP_SRC_SIZE, h << 16 | w);
	video_put(SSPP_SRC_XY, 0);
	video_put(SSPP_OUT_SIZE, dst_h << 16 | dst_w);
	video_put(SSPP_OUT_XY, p->dst_y << 16 | p->dst_x);
	video_put(SSPP_SRC0_ADDR, p->luma);
	video_put(SSPP_SRC1_ADDR, p->chroma);
	video_put(SSPP_SRC_YSTRIDE0, w | w << 16);              /* (pitch 0 low, pitch 1 high: the chroma row is as long as the luma one) */
	video_put(SSPP_SRC_YSTRIDE1, 0);
	video_put(SSPP_SRC_FORMAT, SRC_FORMAT_NV12);
	video_put(SSPP_SRC_UNPACK, SRC_UNPACK_NV12);
	video_put(SSPP_SRC_OP_MODE, SRC_OP_PE_OVERRIDE);
	/* the pixel extension: no fetch and no repeat at the edges, a request of the whole part for each plane (dpu_hw_sspp.c setup_pe_config) */
	video_put(0x100, 0);            /* C0 left/right, top/bottom */
	video_put(0x104, 0);
	video_put(0x110, 0);            /* C1, C2 */
	video_put(0x114, 0);
	video_put(0x120, 0);            /* C3 */
	video_put(0x124, 0);
	video_put(SSPP_REQ_PIXELS_C0, h << 16 | w);
	video_put(SSPP_REQ_PIXELS_C12, (h / 2) << 16 | (w / 2));
	video_put(SSPP_REQ_PIXELS_C3, h << 16 | w);
	video_put(CSC_OP, video_get(CSC_OP) | CSC10_OP_YUV);
	for (unsigned i = 0; i < CSC_WORDS; i++) {
		video_put(CSC_MATRIX_FIRST + 4 * i, csc10_601l[i]);
	}
	video_put(DPU_QSEED + QSEED_STEP(0), p->step[0]);
	video_put(DPU_QSEED + QSEED_STEP(1), p->step[1]);
	video_put(DPU_QSEED + QSEED_STEP(2), p->step[2]);
	video_put(DPU_QSEED + QSEED_STEP(3), p->step[3]);
	video_put(DPU_QSEED + QSEED_PRELOAD, 4u | 3u << 8 | 4u << 16 | 3u << 24);
	video_put(DPU_QSEED + QSEED_SRC_SIZE_Y_RGB_A, h << 16 | w);
	video_put(DPU_QSEED + QSEED_SRC_SIZE_UV, (h / 2) << 16 | (w / 2));
	video_put(DPU_QSEED + QSEED_DST_SIZE, dst_h << 16 | dst_w);
	for (uint32_t i = 0; i < 4; i++) {
		video_put(DPU_QSEED + QSEED_PHASE_INIT_Y_H + 4 * i, 0);
	}
	video_put(DPU_QSEED + QSEED_OP_MODE, SCALER_OP_NV12);
	video_clock_back(force);
	/* before the mixer and control writes, as scanout_show sets scanout.on first: a quiesce in between restores them */
	video.on = true;
	video.pending = true;
	hakios_barrier();
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE2, LM_BLEND_VIDEO_OP);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE2 + 4, LM_CONST_ALPHA_OPAQUE);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE3, LM_BLEND_UI_OP);
	wr(scanout.mdp.base + DPU_LM0 + LM_STAGE3 + 4, LM_CONST_ALPHA_OPAQUE);
	wr(scanout.mdp.base + DPU_CTL0 + CTL_LAYER_LM0, CTL_LAYER_VIDEO);
	hakios_barrier();
	if (video.shown++ < 3) {
		printf("adreno: video: frame %u read back: vig1 src %#x out %#x/%#x luma %#x chroma %#x ystride %#x format %#x unpack %#x "
		    "op %#x pe c0 req %#x; csc op %#x m %#x %#x; scaler op %#x steps %#x %#x %#x %#x dst %#x; lm0 stage 2 %#x %#x, stage 3 %#x %#x; "
		    "ctl0 layer %#x\n", video.shown - 1, video_get(SSPP_SRC_SIZE), video_get(SSPP_OUT_SIZE), video_get(SSPP_OUT_XY),
		    video_get(SSPP_SRC0_ADDR), video_get(SSPP_SRC1_ADDR), video_get(SSPP_SRC_YSTRIDE0), video_get(SSPP_SRC_FORMAT),
		    video_get(SSPP_SRC_UNPACK), video_get(SSPP_SRC_OP_MODE), video_get(SSPP_REQ_PIXELS_C0), video_get(CSC_OP),
		    video_get(CSC_MATRIX_FIRST), video_get(CSC_MATRIX_FIRST + 4), video_get(DPU_QSEED + QSEED_OP_MODE),
		    video_get(DPU_QSEED + QSEED_STEP(0)), video_get(DPU_QSEED + QSEED_STEP(1)), video_get(DPU_QSEED + QSEED_STEP(2)),
		    video_get(DPU_QSEED + QSEED_STEP(3)), video_get(DPU_QSEED + QSEED_DST_SIZE),
		    rd(scanout.mdp.base + DPU_LM0 + LM_STAGE2), rd(scanout.mdp.base + DPU_LM0 + LM_STAGE2 + 4),
		    rd(scanout.mdp.base + DPU_LM0 + LM_STAGE3), rd(scanout.mdp.base + DPU_LM0 + LM_STAGE3 + 4),
		    rd(scanout.mdp.base + DPU_CTL0 + CTL_LAYER_LM0));
	}
	return true;
}

static void
display_probe(uint32_t level)
{
	uint32_t saved_fine = fine, line, frame, shown, counting, frames[2], lines[2], bus;
	uint64_t times[2];

	step = newest_step = 0;
	fine = 1;
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	announce("the display: has its clock controller its bus clock (gcc 0x127004; GCC answers always)");
	if (get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CBCR_OFF) {
		announce("turn the bus clock of the display's clock controller on (gcc 0x127004 bit 0: THE ONE WRITE)");
		put(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR, rd(gcc.base + GCC_DISP_AHB_CBCR) | CBCR_ENABLE);
		sleep_ms(10);
	}
	/*
	 * Turned on, the register still says the clock is off (seen: 0x8000000b). Its bit 1 is
	 * set as the firmware left it: the clock is gated by the hardware itself while nobody
	 * talks to the block, and that is what "off" then means. Linux turns the clock on the same
	 * way, never looks at this bit and reads the clock controller next; so does this, if the
	 * clock is at least asked for.
	 */
	if (!(get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CBCR_ENABLE)) {
		printf("adreno: 0: the display's clock controller has no bus clock, and does not get one: nothing more is read\n");
		goto out;
	}
	announce("the display block's power switch and clocks, in its clock controller (NOT READ BEFORE)");
	get(&dispcc, "mdss_mdp_cbcr", DISPCC_MDSS_MDP_CBCR);
	get(&dispcc, "mdss_pclk0_cbcr", DISPCC_MDSS_PCLK0_CBCR);
	if (!(get(&dispcc, "mdss_core_gdscr", DISPCC_MDSS_CORE_GDSCR) & GDSC_POWER_ON)) {
		printf("adreno: 0: the display block is without power: nothing more is read\n");
		goto out;
	}
	bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	if (bus & CBCR_OFF) {
		/* (seen: the power switch on, the display's own clock and the pixel clock running, this one off: 0x80000000) */
		announce("turn the bus clock of the display block's registers on (dispcc mdss_ahb_cbcr bit 0: THE ONE WRITE THERE)");
		put(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR, bus | CBCR_ENABLE);
		sleep_ms(10);
		bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	}
	if (bus & CBCR_OFF) {
		/* (Linux waits for this bit to go, and gives up if it does not: there is no clock to read the block with) */
		printf("adreno: 0: the bus clock of the display block's registers does not run (%#x): nothing more is read\n", bus);
		goto out;
	}
	if (level >= 2) {
		dpu_pipeline();
	}
	announce("the timing of the interface the panel hangs on (NOT READ BEFORE)");
	get(&disp_intf, "timing_engine_en", INTF_TIMING_ENGINE_EN);
	line = get(&disp_intf, "hsync_ctl", INTF_HSYNC_CTL) >> 16;
	frame = get(&disp_intf, "vsync_period", INTF_VSYNC_PERIOD);
	shown = get(&disp_intf, "display_v_end", INTF_DISPLAY_V_END) - get(&disp_intf, "display_v_start", INTF_DISPLAY_V_START);
	get(&disp_intf, "display_hctl", INTF_DISPLAY_HCTL);
	counting = get(&disp_intf, "frame_line_count_en", INTF_FRAME_LINE_COUNT_EN);
	frames[0] = get(&disp_intf, "frame_count", INTF_FRAME_COUNT);
	lines[0] = get(&disp_intf, "line_count", INTF_LINE_COUNT);
	/* the two counters together, twice, a second apart by our own clock */
	quiet = true;
	for (int i = 0, again = 0; i < 2; i++) {
		frames[i] = rd(disp_intf.base + INTF_FRAME_COUNT);
		lines[i] = rd(disp_intf.base + INTF_LINE_COUNT);
		absolutetime_to_nanoseconds(mach_absolute_time(), &times[i]);
		/* (a frame began between the two reads: once more; but not for ever, for a counter that never holds still) */
		if (rd(disp_intf.base + INTF_FRAME_COUNT) != frames[i] && again++ < 16) {
			i--;
			continue;
		}
		if (i == 0) {
			sleep_ms(1000);
		}
	}
	quiet = false;
	if (line != 0) {
		printf("adreno: 0: THE DISPLAY: %u lines a frame, of which %u shown, %u clocks a line (the device tree's timing "
		    "for 120 frames a second has 2432 lines; for 60, about twice that)\n", frame / line, (shown + 1) / line, line);
	}
	printf("adreno: 0: the interface's counters (frame_line_count_en %#x): frame %u line %u, then frame %u line %u %llu us "
	    "later\n", counting, frames[0], lines[0], frames[1], lines[1], (times[1] - times[0]) / 1000);
	if (line != 0 && frame >= line && frames[1] != frames[0] && times[1] > times[0]) {
		/* in thousandths of a frame a second: the frames gone by, and the part of one that the lines say */
		uint64_t per_frame = frame / line;
		uint64_t gone = (uint64_t)(frames[1] - frames[0]) * per_frame + lines[1] - lines[0];
		uint64_t rate = gone * 1000000000ull / per_frame * 1000 / (times[1] - times[0]);

		printf("adreno: 0: THE PANEL IS SENT %llu.%03llu FRAMES A SECOND (%llu lines in that time)\n", rate / 1000, rate % 1000,
		    gone);
	}
	/* where the scan is, read eight times a millisecond and a bit apart: how fast it goes down the panel */
	for (int i = 0; i < 8; i++) {
		uint64_t nanos;

		absolutetime_to_nanoseconds(mach_absolute_time(), &nanos);
		printf("adreno: 0: the scan: at %llu us line %u of frame %u\n", nanos / 1000 % 1000000, rd(disp_intf.base + INTF_LINE_COUNT),
		    rd(disp_intf.base + INTF_FRAME_COUNT));
		sleep_us(1300);
	}
out:
	fine = saved_fine;
	newest_step = 0;
}

/*
 * Where the panel's own refresh is, for the display driver (iokit/Kernel/MiniIOMobileFramebuffer.cpp,
 * boot-arg fb_scan). Renoir's panel is a command-mode one (redwood's a video one: hakios_display_scan_video() below) (display_probe() there, 30 October: intf1's
 * timing engine off, its frame counter counting 60.0 a second): at every tearing-effect edge of the
 * panel the display controller reads the framebuffer out to it, about 8.6 ms, its line counter going
 * 1 to 2400, and stands still at line 1 in between. The same chain of checks as display_probe() comes
 * first, quietly: the clock controller's bus clock (GCC), the display block's power switch, the bus
 * clock of its registers -- turned on where off, exactly the two writes display_probe() makes, nothing
 * else written -- and every read after that looks again that the last of them still runs.
 */
static bool scan_ready, scan_video;

/*
 * A video panel (redwood's, display_probe() there: intf1's timing engine on, 476 clocks a line, 2432 lines a refresh at
 * 119.93 Hz, the picture's rows on lines 12 to 2411) is read out without pause: the line counter goes 0 to 2431 and
 * round again, a row read 12 lines after its number. What follows is the same -- a band of rows written between two
 * readouts of it -- with the readouts back to back.
 */
bool
hakios_display_scan_video(void)
{
	return scan_ready && scan_video;
}

/*
 * The display block's registers reachable: its bus clocks on and its power switch found on (both checked, the clocks
 * turned on where off). For the panel's scan (the feature display-scan) and for scan-out (fb_scanout=, which needs
 * the registers but not the INTF's counters: on the Mi 9T's command-mode panel those stand still, so display-scan is not
 * listed there while scan-out works).
 */
static bool
display_block_up(void)
{
	uint32_t clock;

	if (!display_layout_known()) {
		return false;                   /* (the board does not say where) */
	}
	need(&gcc);
	need(&dispcc);
	if (gcc.base == 0 || dispcc.base == 0) {
		return false;
	}
	clock = rd(gcc.base + GCC_DISP_AHB_CBCR);
	if (!(clock & CBCR_ENABLE)) {
		wr(gcc.base + GCC_DISP_AHB_CBCR, clock | CBCR_ENABLE);
		sleep_ms(10);
		if (!(rd(gcc.base + GCC_DISP_AHB_CBCR) & CBCR_ENABLE)) {
			return false;
		}
	}
	if (!(rd(dispcc.base + DISPCC_MDSS_CORE_GDSCR) & GDSC_POWER_ON)) {
		return false;
	}
	clock = rd(dispcc.base + DISPCC_MDSS_AHB_CBCR);
	if (clock & CBCR_OFF) {
		wr(dispcc.base + DISPCC_MDSS_AHB_CBCR, clock | CBCR_ENABLE);
		sleep_ms(10);
		if (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CBCR_OFF) {
			return false;
		}
	}
	return true;
}

bool
hakios_display_scan_start(void)
{
	if (scan_ready) {
		return true;
	}
	if (!hakios_board_has(HAKIOS_HAS_DISPLAY_SCAN) || !display_block_up()) {
		return false;
	}
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	need(&disp_intf);
	scan_ready = disp_intf.base != 0;
	scan_video = scan_ready && rd(disp_intf.base + INTF_TIMING_ENGINE_EN) != 0;   /* (its own timing: a video panel) */
	return scan_ready;
}

/* The panel interface's frame counter and the line it is reading out now (1 between frames). */
bool
hakios_display_scan(uint32_t *frame, uint32_t *line)
{
	if (!scan_ready) {
		return false;
	}
	if (dispcc.base == 0 || (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CBCR_OFF)) {
		scan_ready = false;             /* somebody took the registers' clock: never read them again */
		return false;
	}
	*line = rd(disp_intf.base + INTF_LINE_COUNT);
	*frame = rd(disp_intf.base + INTF_FRAME_COUNT);
	return true;
}

/*
 * The panel's refresh as an interrupt (boot-arg fb_te_vsync=1, asked by the display driver). A command-mode panel's INTF
 * counters stand still (above), but the tear check of ping-pong 0 (cmdpanel.c, panel_autorefresh=2) counts lines from every
 * tear-effect pulse of the panel, and raises the ping-pong's RD_PTR interrupt when its counter reaches RD_PTR_IRQ (vdisplay+1:
 * a line after the pulse, the moment the panel starts being read). So the interrupt comes once a refresh, locked to the panel.
 *   - registers (MDP's top block, `qcom,sde-off = <0x1000>' in Android's xiaomi-sdmmagpie DT, so 0xae01000 with mdp_phys
 *     0xae00000; Linux dpu_hwio.h): INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18; the bit is
 *     DPU_INTR_PING_PONG_0_RD_PTR = BIT(12) (dpu_hw_interrupts.c). The MDSS top level has only HW_INTR_STATUS (+0x10 of
 *     0xae00000, no enable): the line to the GIC is the MDP's status & enable.
 *   - the line: mdss_mdp `interrupts = <0 83 0>' there: SPI 83, GIC interrupt 115, attached as a level interrupt.
 * The handler clears the bit and calls back with mach_absolute_time(). It gives up (masks the interrupt) if the line is
 * raised by something that is not the bit, 20000 times.
 */
#define TE_MDP_TOP              0x1000u         /* from the block's page (mdp_phys 0xae00000): qcom,sde-off */
#define TE_PP0_OFFSET           0x71000u        /* qcom,sde-pp-off[0]: where the board's display { pingpong } is from mdp_phys */
#define TE_INTR_EN              0x10u
#define TE_INTR_STATUS          0x14u
#define TE_INTR_CLEAR           0x18u
#define TE_PP0_RD_PTR           (1u << 12)
/*
 * SDE 5.x keeps the tear check in the INTF (cmdpanel.c), with its own small interrupt block: Android's sde_hw_interrupts.c
 * MDP_INTF_TEAR_INTF_1_IRQ_OFF 0x6e800 from mdp_phys (INTF_1 = qcom,sde-intf-off[1] 0x6b800), EN +0 STATUS +4 CLEAR +8,
 * SDE_INTR_INTF_TEAR_RD_PTR = BIT(2); same MDSS line.
 */
#define TE_ITEAR_OFFSET         0x6e800u
#define TE_INTF1_OFFSET         0x6b800u
#define TE_ITEAR_EN             0x0u
#define TE_ITEAR_STATUS         0x4u
#define TE_ITEAR_CLEAR          0x8u
#define TE_ITEAR_RD_PTR         (1u << 2)
#define TE_INTF_TEAR_LINE_COUNT 0x2b0u
#define TE_MDSS_SPI             83
#define TE_STORM                20000
#define TE_PP_TEAR_CHECK_EN     0x000u
#define TE_PP_SYNC_CONFIG_VSYNC 0x004u
#define TE_PP_RD_PTR_IRQ        0x020u

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
bool hakios_display_te_start(void (*callback)(uint64_t at));
bool hakios_display_te_alive(void);

static vm_offset_t te_top, te_pp, te_itear, te_intf;
static void (*te_callback)(uint64_t at);
/*
 * The display's underruns (a test of whether the pipe's fetch kept up), seen at each refresh interrupt: the top block's status has
 * them whether enabled or not (Linux dpu_hw_interrupts.c reads it whole, clears it whole, then masks it with the enabled ones):
 * INTF_0..3 UNDERRUN = BIT(24), BIT(26), BIT(28), BIT(30). Read and cleared here, counted: hakios_display_underruns().
 */
#define TE_INTF_UNDERRUNS       (1u << 24 | 1u << 26 | 1u << 28 | 1u << 30)
static uint64_t te_underruns, te_underrun_at[16];

/* The refresh interrupts that found an underrun so far, and when the first 16 of them came (mach_absolute_time) */
uint64_t hakios_display_underruns(uint64_t at[16]);
uint64_t
hakios_display_underruns(uint64_t at[16])
{
	for (int i = 0; at != NULL && i < 16; i++) {
		at[i] = te_underrun_at[i];
	}
	return __atomic_load_n(&te_underruns, __ATOMIC_SEQ_CST);
}
static bool te_attached;
static uint64_t te_spurious, te_intf_count;

static void
te_handler(__unused void *context, __unused uint32_t intid)
{
	uint32_t status = rd(te_top + TE_INTR_STATUS), enabled = rd(te_top + TE_INTR_EN);
	uint32_t istatus = te_itear ? rd(te_itear + TE_ITEAR_STATUS) : 0;

	if ((status & TE_PP0_RD_PTR) || (istatus & TE_ITEAR_RD_PTR)) {
		uint64_t at = mach_absolute_time();

		if (status & TE_PP0_RD_PTR) {
			wr(te_top + TE_INTR_CLEAR, TE_PP0_RD_PTR);
		}
		if (status & TE_INTF_UNDERRUNS) {
			uint64_t k = __atomic_fetch_add(&te_underruns, 1, __ATOMIC_SEQ_CST);

			if (k < 16) {
				te_underrun_at[k] = at;
			}
			wr(te_top + TE_INTR_CLEAR, status & TE_INTF_UNDERRUNS);
		}
		if (istatus) {
			wr(te_itear + TE_ITEAR_CLEAR, istatus);
		}
		if (istatus & TE_ITEAR_RD_PTR) {
			__atomic_fetch_add(&te_intf_count, 1, __ATOMIC_SEQ_CST);
		}
		{
			uint64_t prev = te_last, dt = at - prev, lo, hi;

			nanoseconds_to_absolutetime(10000000, &lo);
			nanoseconds_to_absolutetime(25000000, &hi);
			if (prev != 0 && dt > lo && dt < hi) {
				te_period = te_period != 0 ? te_period - te_period / 16 + dt / 16 : dt;
			}
		}
		__atomic_store_n(&te_last, at, __ATOMIC_SEQ_CST);
		__atomic_fetch_add(&te_count, 1, __ATOMIC_SEQ_CST);
		if (scanout.open) {
			scanout_try_latch(true);
		}
		thread_wakeup((event_t)&te_wake_event);
		if (scanout_latch_hook != NULL) {
			scanout_latch_hook();
		}
		if (te_callback != NULL) {
			te_callback(at);
		}
	} else {
		if (status & enabled) {
			wr(te_top + TE_INTR_CLEAR, status & enabled);   /* (a bit somebody left enabled) */
		}
		if (__atomic_add_fetch(&te_spurious, 1, __ATOMIC_SEQ_CST) > TE_STORM && !te_given_up) {
			te_given_up = true;
			gic_v3_spi_mask(TE_MDSS_SPI + 32);
		}
	}
}

/* False: not started (the reason is said), the display driver keeps its timer. */
bool
hakios_display_te_start(void (*callback)(uint64_t at))
{
	const struct hakios_board *board = hakios_board();
	vm_offset_t pp;
	uint32_t en, line;
	kern_return_t kr;

	if (te_on) {
		return !te_given_up;
	}
	if (board == NULL || board->display.pingpong < TE_PP0_OFFSET || !display_layout_known() || !display_block_up()) {
		printf("adreno: te: the board does not say where ping-pong 0 is, or the display block is not up: no TE interrupt\n");
		return false;
	}
	pp = ml_io_map(board->display.pingpong, 0x100);
	te_top = ml_io_map(board->display.pingpong - TE_PP0_OFFSET + TE_MDP_TOP, 0x1000);
	if (pp == 0 || te_top == 0) {
		printf("adreno: te: the registers could not be mapped\n");
		return false;
	}
	if (!(rd(pp + TE_PP_TEAR_CHECK_EN) & 1) || !(rd(pp + TE_PP_SYNC_CONFIG_VSYNC) & (1u << 19))) {
		printf("adreno: te: ping-pong 0's tear check is off (panel_autorefresh=2 programs it): no TE interrupt\n");
		return false;
	}
	line = rd(pp + 0x02c);
	en = rd(te_top + TE_INTR_EN);
	printf("adreno: te: mdp top %#x: intr_en %#x status %#x; pp0 rd_ptr_irq line %u, line counter %u\n",
	    (uint32_t)(board->display.pingpong - TE_PP0_OFFSET + TE_MDP_TOP), en, rd(te_top + TE_INTR_STATUS),
	    rd(pp + TE_PP_RD_PTR_IRQ), line);
	te_pp = pp;
	te_intf = ml_io_map(board->display.intf, 0x300);
	te_itear = ml_io_map(board->display.pingpong - TE_PP0_OFFSET + TE_ITEAR_OFFSET, 0x100);
	{
		vm_offset_t mdss = ml_io_map(board->display.pingpong - TE_PP0_OFFSET, 0x1000);

		printf("adreno: te: MDSS hw rev %#x; intf tear block: vsync_sel %#x en %#x cfg %#x line %u; its irq block en %#x status %#x\n",
		    mdss ? rd(mdss) : 0, te_intf ? rd(te_intf + 0x280) : 0, te_intf ? rd(te_intf + 0x284) : 0, te_intf ? rd(te_intf + 0x288) : 0,
		    te_intf ? rd(te_intf + TE_INTF_TEAR_LINE_COUNT) : 0, te_itear ? rd(te_itear + TE_ITEAR_EN) : 0,
		    te_itear ? rd(te_itear + TE_ITEAR_STATUS) : 0);
	}
	te_callback = callback;
	kr = gic_v3_spi_attach(TE_MDSS_SPI + 32, false, te_handler, NULL);
	if (kr != KERN_SUCCESS) {
		printf("adreno: te: the display's interrupt (SPI %d) could not be taken (%d)\n", TE_MDSS_SPI, (int)kr);
		return false;
	}
	te_attached = true;
	wr(te_top + TE_INTR_CLEAR, TE_PP0_RD_PTR);
	wr(te_top + TE_INTR_EN, en | TE_PP0_RD_PTR);
	if (te_itear != 0) {
		wr(te_itear + TE_ITEAR_CLEAR, 0xffffffffu);
		wr(te_itear + TE_ITEAR_EN, rd(te_itear + TE_ITEAR_EN) | TE_ITEAR_RD_PTR);
	}
	hakios_barrier();
	te_on = true;
	printf("adreno: te: ping-pong 0's RD_PTR interrupt on (SPI %d, level): once a refresh\n", TE_MDSS_SPI);
	return true;
}

/* What the interrupt sees, for the display driver's periodic line: handler runs, ones that were not ours, MDP status/enable, PP0's line counter and tear check. */
extern int hakios_cmdpanel_te_level(void);
/* The TE pin's level sampled 700 times 25 us apart (a refresh and a bit): (high samples) << 16 | level changes. */
static uint32_t
te_gpio_toggles(void)
{
	uint32_t high = 0, changes = 0;
	int last = hakios_cmdpanel_te_level(), now;

	if (last < 0) {
		return 0xffffffffu;
	}
	for (unsigned i = 0; i < 700; i++) {
		spin_us(25);
		now = hakios_cmdpanel_te_level();
		high += now > 0;
		changes += now != last;
		last = now;
	}
	return high << 16 | changes;
}

void hakios_display_te_info(uint64_t *irqs, uint64_t *spurious, uint32_t *status, uint32_t *enable, uint32_t *line, uint32_t *tear);
void hakios_display_te_info2(uint64_t *intf_irqs, uint32_t *intf_line, uint32_t *intf_en, uint32_t *intf_status, uint32_t *gpio);
void
hakios_display_te_info2(uint64_t *intf_irqs, uint32_t *intf_line, uint32_t *intf_en, uint32_t *intf_status, uint32_t *gpio)
{
	*intf_irqs = te_intf_count;
	*intf_line = te_intf ? rd(te_intf + TE_INTF_TEAR_LINE_COUNT) : 0;
	*intf_en = te_itear ? rd(te_itear + TE_ITEAR_EN) : 0;
	*intf_status = te_itear ? rd(te_itear + TE_ITEAR_STATUS) : 0;
	*gpio = te_gpio_toggles();
}

void
hakios_display_te_info(uint64_t *irqs, uint64_t *spurious, uint32_t *status, uint32_t *enable, uint32_t *line, uint32_t *tear)
{
	*irqs = te_count;
	*spurious = te_spurious;
	*status = te_top ? rd(te_top + TE_INTR_STATUS) : 0;
	*enable = te_top ? rd(te_top + TE_INTR_EN) : 0;
	*line = te_pp ? rd(te_pp + 0x02c) : 0;
	*tear = te_pp ? rd(te_pp + TE_PP_TEAR_CHECK_EN) : 0;
}

/* Interrupts keep coming (not given up). */
bool
hakios_display_te_alive(void)
{
	return te_on && !te_given_up;
}

/*
 * Boot-arg gpu=1: is this the phone, and is its GPU's firmware in the small image? Then the
 * GPU is started and kept for the system to draw with, which is what
 * "adreno=21 adreno_skip=0x1c00 adreno_pause=0 adreno_keep=1" asks for at length: the steps
 * that only look (10 to 12) left out, no pauses, no watch. On a board without a GPU profile -- QEMU,
 * a phone whose board file lists no "gpu-a660" -- this is not reached, and not one register of the
 * above is touched.
 */
static bool
start_by_itself(void)
{
	static const char *const files[] = { "a660_gmu.bin", "a660_sqe.fw", "a660_zap.mdt", "a660_zap.b02" };
	/* where the steps read it from: the profile's firmware directory (gpu { } firmware) */
	const char *directory = gpu_profile ? gpu_profile->firmware_directory : "fw";
	const char *missing = NULL;
	uint64_t size;

	if (gpu_profile == NULL) {
		printf("adreno: THE GPU IS NOT STARTED: this board has no GPU profile\n");
		return false;
	}
	image_asked_quietly = true;
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]) && missing == NULL; i++) {
		if (image_file(directory, files[i], &size) == NULL) {
			missing = files[i];
		}
	}
	image_asked_quietly = false;
	if (missing != NULL) {
		printf("adreno: THE GPU IS NOT STARTED: the small image has no %s/%s (the phone's /vendor/firmware/%s goes into "
		    "fw-gpu/); the system draws with its software renderer\n", directory, missing, missing);
		return false;
	}
	return true;
}

/*
 * Called while the system starts, before there is a root file system, and the start waits: for
 * as long as the steps and the watch after them last, nothing else writes to the log, so that
 * its end -- all that the loader's notes keep -- is about what is being done here.
 */
/*
 * Where the blocks are: the SoC file's adreno { } (and clocks { } for the global clock controller, rpmh { }
 * for the command database), of the board this kernel runs on. False when one is not given: nothing of
 * the GPU is touched at an address somebody guessed.
 */
static bool
blocks_of_board(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->adreno.gpu == 0 || board->adreno.gmu == 0 || board->adreno.gpucc == 0 ||
	    board->adreno.cx_misc == 0 || board->adreno.rscc == 0 || board->adreno.smmu == 0 || board->adreno.pdc == 0 ||
	    board->adreno.qfprom == 0 || board->clocks.gcc == 0 || board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return false;
	}
	gcc.phys = board->clocks.gcc;
	dispcc.phys = board->clocks.dispcc;     /* (0 without a display block described: display_layout_known() says) */
	qfprom.phys = board->adreno.qfprom;
	gpucc.phys = board->adreno.gpucc;
	gmu.phys = board->adreno.gmu;
	gpu.phys = board->adreno.gpu;
	gbif.phys = board->adreno.gpu + 4 * 0x3c00;
	cx_misc.phys = board->adreno.cx_misc;
	rscc.phys = board->adreno.rscc;
	smmu.phys = board->adreno.smmu;
	pdc.phys = board->adreno.pdc;
	tsens.phys = board->adreno.tsens;
	return true;
}

void
hakios_adreno_init(void)
{
	if (gpu_is_a618()) {
		/* (display_probe= reads the display block, not the GPU: on an A618 board as on any other, before the handover) */
		uint32_t probe = 0;

		if (PE_parse_boot_argn("display_probe", &probe, sizeof(probe)) && probe) {
			if (display_layout_known()) {
				display_probe(probe);
			} else {
				printf("adreno: display_probe: this board's SoC file has no display { } intf1 and clocks { }: nothing read\n");
			}
		}
		a618_adreno_init();
		return;
	}
	static const char *const what[] = {
		"", "the clocks outside", "the fuses", "the clock controller", "the CX half's power", "the clocks", "the first words",
		"the GMU's RPMh sequencer", "the SMMU", "an SMMU context", "the GMU's memory", "TrustZone", "the zap shader's header",
		"the GMU's address space", "the GMU's firmware", "the GMU's start", "the GMU's message queues", "the 3D core's power",
		"the 3D core's address space", "the zap shader", "the 3D core's start", "the 3D core's first commands", "a frame"
	};
	uint32_t only = 0, done = 0, failed = 0, keep = 0;
	bool by_itself = false;

	if (!hakios_board_has(HAKIOS_HAS_GPU_A660)) {
		return;                 /* no Adreno on this board: nothing to say */
	}
	gpu_profile = adreno_profile_for_board();
	if (gpu_profile == NULL) {
		printf("adreno: disabled: the board lists \"gpu-a660\" but its board.dts has no usable gpu { } section\n");
		return;
	}
	if (!blocks_of_board()) {
		printf("adreno: disabled: the SoC file does not say where the GPU's blocks are (adreno { }, clocks { }, rpmh { })\n");
		gpu_profile = NULL;
		return;
	}
	printf("adreno: %s: %s (chip %#x), %u speeds up to %u MHz, default %u MHz\n", gpu_profile->board, gpu_profile->model,
	    gpu_profile->chip_id, gpu_profile->speed_count - 1, gpu_profile->speeds[gpu_profile->speed_count - 1].khz / 1000,
	    gpu_profile->speeds[gpu_profile->default_speed].khz / 1000);

	/* display_clocks=1: an opt-in, read-only look at the display clocks' state. MDP itself is deliberately not touched. */
	uint32_t display_clock_probe = 0;
	if (PE_parse_boot_argn("display_clocks", &display_clock_probe, sizeof(display_clock_probe)) && display_clock_probe &&
	    display_layout_known()) {
		const struct hakios_board *board = hakios_board();

		need(&gcc);
		if (gcc.base) {
			uint32_t cfg = rd(gcc.base + board->clocks.gcc_disp_ahb_cbcr);
			printf("display-clocks: gcc display ahb %#x\n", cfg);
			if (cfg & 1) {
				vm_offset_t cc = ml_io_map(board->clocks.dispcc, 0x5000);
				if (cc) {
					uint32_t gdsc = rd(cc + board->clocks.dispcc_mdss_gdscr), ahb = rd(cc + board->clocks.dispcc_mdss_ahb_cbcr);
					printf("display-clocks: gdsc %#x mdss ahb %#x\n", gdsc, ahb);
				}
			} else printf("display-clocks: upstream clock disabled; not reading DISPCC\n");
		}
	}
	if (PE_parse_boot_argn("display_probe", &only, sizeof(only)) && only) {
		if (display_layout_known()) {
			display_probe(only);
		} else {
			printf("adreno: display_probe=1: this board's SoC file has no display { } intf1 and clocks { }: nothing read\n");
		}
	}
	if (!PE_parse_boot_argn("adreno", &last_step, sizeof(last_step))) {
		if (!(PE_parse_boot_argn("gpu", &only, sizeof(only)) && only) || !start_by_itself()) {
			return;
		}
		by_itself = true;
		last_step = 21;
		skip_steps = 1u << 10 | 1u << 11 | 1u << 12;
		pause_ms = 0;
		watch_seconds = 0;
		keep = 1;
	}
	PE_parse_boot_argn("adreno_skip", &skip_steps, sizeof(skip_steps));
	if (PE_parse_boot_argn("adreno_only", &only, sizeof(only)) && only > 0 && only <= STEPS) {
		last_step = only;
		skip_steps = ~(1u << only);
	}
	PE_parse_boot_argn("adreno_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("adreno_fine", &fine, sizeof(fine));
	if (last_step == 0) {
		return;                                 /* (adreno=0: the GPU is left alone) */
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	PE_parse_boot_argn("adreno_watch", &watch_seconds, sizeof(watch_seconds));
	for (newest_step = last_step; newest_step > 0 && (skip_steps & 1u << newest_step); newest_step--) {
	}

	printf("adreno: steps up to %u, without those in mask %#x; step %u is the new one and waits %u ms %s\n", last_step,
	    skip_steps, newest_step, pause_ms, fine ? "before every access" : "after each announcement");
	for (step = 1; step <= last_step; step++) {
		if (skip_steps & 1u << step) {
			continue;
		}
		if (!steps[step - 1]()) {
			printf("adreno: step %u: FAILED; the steps after it are not attempted\n", step);
			failed = step;
			break;
		}
		printf("adreno: step %u: done\n", step);
		done = step;
	}
	PE_parse_boot_argn("adreno_keep", &keep, sizeof(keep));
	if (keep) {
		if (done >= 21 && failed == 0 && core_runs) {        /* (step 22 asked for and failed: a core not to be kept) */
			gpu_free[0].start = GPU_ADDRESSES_START;
			gpu_free[0].size = GPU_ADDRESSES_SIZE;
			gpu_free_count = 1;
			bzero((void *)core_scratch.memory, 4096);
			to_memory(core_scratch.memory, 4096);
			PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
			PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
			PE_parse_boot_argn("gpu_recover", &gpu_recover, sizeof(gpu_recover));
			/* before any client exists: gpu_address_span() must not change under a live buffer */
			PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
			gpu_kept = true;
			quiet = true;
			printf("adreno: THE GPU STAYS ON for the system to draw with: the service HakiosGPU\n");
			if (gpu_va != 0) {
				printf("adreno: the 3D core's addresses: %#llx..%#llx are the kernel's to give, "
				    "%llu KB a time%s (gpu_va=%u)\n", GPU_ADDRESSES_START,
				    GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE - 1, GPU_ADDRESS_GRANULE >> 10,
				    gpu_va >= 2 ? ", with that much again left unmapped after every buffer" : "",
				    gpu_va);
			}
			HakiosGPUStart();
			return;
		}
		if (!by_itself) {
			printf("adreno: not kept: the steps did not get as far as a 3D core that takes commands\n");
		}
	}
	if (by_itself) {
		/* (one line for whoever wonders why the picture is drawn slowly; the steps' own lines are above it) */
		printf("adreno: THE GPU IS NOT STARTED: step %u (%s) failed; the system draws with its software renderer\n",
		    failed != 0 ? failed : 21, what[failed != 0 && failed <= STEPS ? failed : 21]);
	}
	/*
	 * Punishment for a write may come late (a reset some 17 seconds after it has been seen):
	 * keep the end of the log saying where things stand.
	 */
	for (uint32_t second = 1; second <= watch_seconds; second++) {
		sleep_ms(1000);
		printf("adreno: alive %u s after step %u; %s\n", second, done, last_write);
	}
	/*
	 * (a run that stopped where adreno=N asked, no step failed, leaves CX and its clocks as they are for the next kernel's
	 * adreno_only=N+1; the CX of one whose step failed is switched off again, as is everything after step 13's)
	 */
	if (failed == 0) {
		cx_ours = false;
	}
	gpu_block_stop();
	if (PE_parse_boot_argn("adreno_return", &only, sizeof(only)) && only) {
		printf("adreno: over; back to the loader (adreno_return)\n");
		loader_return();
	}
	printf("adreno: over; the system goes on starting\n");
}
