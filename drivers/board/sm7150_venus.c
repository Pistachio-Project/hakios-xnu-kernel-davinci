/*
 * The SM7150's video engine ("Venus", VPU5/IRIS1, HFI generation 1): Qualcomm's hardware H.264/HEVC decoder of the
 * Pixel 4a and, on the same SoC, of the Mi 9T (davinci: carveout 0x93400000, iris clock 192 MHz). Brought up in steps,
 * as the audio DSP was (adsp.c). Boot-arg venus=N runs steps 1 to N once, about venus_delay seconds after the kernel
 * starts (default 60: after the modem and the audio DSP), and says what each did; venus=8 includes the opt-in encoder
 * test (ten synthetic NV12 frames to H.264, then to HEVC). Off unless venus is given.
 *
 *   1  PROBE   read only: the GCC video clocks, the SMMU's stream matches for the video SIDs (0x1080 mask 0x60), the
 *              MM2/MM3 BCMs in cmd-db; the video clock controller only when its AHB clock is on.
 *   2  POWER   MM2 + MM3 bandwidth, gcc_video_ahb (HW_CTL cleared) and gcc_video_axi, video PLL0 at 384 MHz (L 0x14; the
 *              Pixel's L 0x19 is not used on davinci), the iris clock 192 MHz, GDSCs mvsc and mvs0, the branch clocks;
 *              the wrapper's HW version read; then everything off again in the opposite order.
 *   3  FIRMWARE venus.mdt and venus.bNN (the image's fw/) into the carveout at 0x93400000, authenticated and started by
 *              TrustZone (PAS 9), the video memory protection set; the core's status read; then PAS shutdown.
 *   4  HFI     the queue block (3 MiB of the loader's low memory) shown to the core at IOVA 0x40000000 through an SMMU
 *              bank of its own (SIDs 0x1080 mask 0x60), the queue table, CTRL_INIT; SYS_INIT and the firmware's
 *              image version asked; then shut down as step 3.
 *   5  SESSION an H.264 decoder session opened (SESSION_INIT) and closed (SESSION_END).
 *   6  DECODE  venus-test.h264 (the image's fw/: a 320x240 clip of ffmpeg's testsrc, 10 frames) decoded in split mode
 *              (UBWC reference frames on OUTPUT, linear NV12 on OUTPUT2), buffers in wired kernel memory shown at
 *              IOVA 0x40400000; each frame's luma CRC32 said, to compare with ffmpeg's decode of the same clip.
 *   7  SERVICE the HakiosVideo IOKit service (drivers/iokit/BoardVideo.cpp) for VideoToolbox's decoder of ours
 *              (components/video/video_decoder.c; boot-arg hakios_vdec=1 as well, it is off without): the core stays
 *              running, one H.264 or HEVC (Main, 8-bit) session at a time, decoded into VideoToolbox's own surfaces
 *              (hakios_vzc=0: copied). Boot-arg venus_auto=1 (with venus=7; on by default on davinci): the core is not started at the
 *              boot but at the first client's open, and shut down venus_idle seconds (default 10) after the last session
 *              closed: nothing of the video block runs, powered or voted, while no one decodes.
 *
 *              The same service encodes for VideoToolbox's encoder of ours (components/video/video_encoder.c; boot-arg
 *              hakios_venc=0 turns it off): one session at a time of either kind.
 *   8  ENCODE  ten synthetic 320x240 NV12 frames submitted to an H.264 encoder; output sizes, prefix bytes and CRC32.
 *              HFI 1.x property IDs/layouts follow msm_vidc hfi_helper.h; every firmware reply is logged verbatim.
 *
 * The register facts and the order are Yofuness/ios-sunfish's (MIT; phone/wifi/venus_core.c, docs/features/video.md:
 * the iOS 16.5 port of this phone, which decoded H.264 and HEVC with it), there from downstream msm-4.14's
 * videocc-sdmmagpie.c and msm_vidc venus_hfi.c. Their rules against hard resets are kept as code: no access to the
 * video clock controller while gcc_video_ahb is off, none to the core unless every clock and GDSC it needs is on, no
 * MX/CX vote.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc */
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "board.h"
#include "mmio.h"
#include "scm.h"
#include "venus_hfi_encode.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void loader_log_line(const char *line);
extern kern_return_t thread_terminate(thread_t);
extern int hakios_rpmh_bcm_votes(const char *const *names, unsigned n, uint32_t vote);       /* sm7150_rpmh.c */
extern int hakios_rpmh_crypto_vote_video(uint32_t vote);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);  /* image.c */
extern uint64_t hakios_lowdma_take(size_t bytes, uint8_t **virt);      /* MiniIOSurface.cpp: below 4 GiB, write-combined */
struct hakios_smmu_space;                                               /* sm7150_mpss.c */
extern struct hakios_smmu_space *hakios_sm7150_smmu_space(const uint32_t *sids, const uint32_t *masks, unsigned n, uint64_t iova,
    uint64_t size);
extern bool hakios_sm7150_smmu_space_map(struct hakios_smmu_space *sp, uint64_t iova, uint64_t pa, uint64_t bytes);
extern int hakios_sm7150_smmu_space_bank(const struct hakios_smmu_space *sp);
extern void hakios_sm7150_smmu_space_unmap(struct hakios_smmu_space *sp, uint64_t iova, uint64_t bytes);
extern bool hakios_sm7150_smmu_space_set(struct hakios_smmu_space *sp, uint64_t iova, uint64_t pa, uint64_t bytes);
extern void hakios_sm7150_smmu_space_sync(struct hakios_smmu_space *sp);
extern void hakios_sm7150_smmu_space_fault(const struct hakios_smmu_space *sp, uint32_t *fsr, uint64_t *far, uint32_t *gfsr,
    uint32_t *gfsynr1);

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
#define GDSC_MVS1               0x8b4u          /* CVP: left off. VBR encoding runs a motion pass on it, and powered, its first picture froze the whole phone (logs/105913) */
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
#define WRAP_INTR_STATUS        0xe000cu
#define WRAP_INTR_MASK          0xe0010u        /* a 1 keeps it from us; bit 2 the firmware's messages, bit 4 its watchdog */
#define WRAP_INTR_CLEAR         0xe0014u
#define INTR_WATCHDOG           0x10u
#define INTR_OURS               (0x4u | INTR_WATCHDOG)
#define VENUS_IRQ_SPI           174u            /* level (msm_vidc: "PDC-GIC 206 Level" in Android's /proc/interrupts, 32 more) */
#define WRAP_CPU_CLKCFG         0xe2000u        /* clock_config_on_enable_vpu5 (venus_hfi.c) */
#define WRAP_CPU_CGCDIS         0xe2010u
#define WRAP_CPU_STATUS         0xe2014u
#define CPU_CS                  0xd2000u
#define CS_A2H_CLEAR            (CPU_CS + 0x1c) /* the firmware's soft interrupt to us taken back */
#define CS_DSP_QTBL_ADDR        (CPU_CS + 0x34) /* setup_dsp_uc_memmap_vpu5 */
#define CS_DSP_UC_ADDR          (CPU_CS + 0x38)
#define CS_DSP_UC_SIZE          (CPU_CS + 0x3c)
#define CTRL_INIT               (CPU_CS + 0x48)
#define CTRL_STATUS             (CPU_CS + 0x4c) /* bit 0 init done, 7:1 an error (4: a bad UC region) */
#define QTBL_INFO               (CPU_CS + 0x50)
#define QTBL_ADDR               (CPU_CS + 0x54)
#define VERSION_INFO            (CPU_CS + 0x58)
#define SFR_ADDR                (CPU_CS + 0x5c)
#define UC_ADDR                 (CPU_CS + 0x64)
#define UC_SIZE                 (CPU_CS + 0x68)
#define IC_SOFTINT              0xdf018u        /* bit 15: the host's doorbell to the core */
#define SOFTINT_H2A             (1u << 15)
#define ST_INIT                 1u
#define ST_ERROR                0xfeu

/* the HFI queues (venus_hfi.h): a table, three queues (commands, messages, debug), the SFR page; 1 MiB aligned */
#define VIDEO_SIDS              0x1080u         /* venus_ns: 0x1080 with mask 0x60; never 0x1081/0x1083/0x1084 */
#define VIDEO_SID_MASK          0x60u
#define IOVA_BASE               0x40000000ull   /* inside the non-secure pool 0x25800000-0xe0000000 */
#define IOVA_SIZE               0x10000000ull   /* 256 MiB */
#define QSHARED                 0x300000u
#define QTBL_SIZE               0x1c8u
#define QHDR0                   0x120u
#define QHDR_SIZE               0x38u
#define QSIZE                   0xc8000u
#define QWORDS                  (QSIZE / 4)
#define SFR_OFF                 0x2fe000u
#define SFR_SIZE                0x1000u
#define QH_RX_REQ               0x20u
#define QH_READ                 0x30u
#define QH_WRITE                0x34u
#define HFI_CMD_SYS_INIT        0x10001u
#define HFI_CMD_SYS_GET_PROPERTY 0x10006u
#define HFI_MSG_SYS_INIT_DONE   0x20001u
#define HFI_MSG_SYS_DEBUG       0x20004u
#define HFI_MSG_SYS_PROPERTY_INFO 0x2000au
#define HFI_MSG_EVENT_NOTIFY    0x21001u
#define EV_SESSION_ERR          2u
#define HFI_ERR_SESSION_CMDSIZE 0x100eu
#define HFI_PROPERTY_SYS_IMAGE_VERSION 0x6u
#define HFI_PROPERTY_PARAM_CODEC_SUPPORTED 0x1009u              /* { dec_codecs, enc_codecs } (mainline hfi_helper.h:444,1034) */
#define HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED 0x1010u      /* { max_sessions } */
#define HFI_CMD_SYS_SESSION_INIT 0x10007u       /* {size, type, session, domain, codec} */
#define HFI_CMD_SYS_SESSION_END 0x10008u
#define HFI_MSG_SYS_SESSION_INIT_DONE 0x20006u
#define HFI_MSG_SYS_SESSION_END_DONE 0x20007u
#define HFI_DOMAIN_DECODER      2u
#define HFI_DOMAIN_ENCODER      1u              /* (msm_vidc vidc_hfi_helper.h:20) */
#define HFI_CODEC_H264          2u
#define HFI_CODEC_HEVC          0x2000u         /* (also the bit of the decode mask SYS_INIT_DONE gives) */
#define SESSION_ID              0x76656e75u     /* any cookie: "venu" */

/* the firmware: TrustZone's PAS 9, into the carveout the tree reserves (pil_video_region) */
#define PAS_VENUS               9
#define FW_MEMORY               0x93400000ull   /* xiaomi-sdmmagpie.dts pil_video_region (no-map), inside the loader's reserved block */
#define FW_SIZE                 0x00500000ull
#define MDT_RELOC               (1u << 27)
#define MDT_TYPE_HASH           (2u << 24)
#define SCM_MP_VIDEO_VAR        SCM_CALL(12, 8) /* TZBSP_MEM_PROTECT_VIDEO_VAR: the content-protected ranges */
#define CP_SIZE                 0x25800000u     /* (venus_hfi.c __protect_cp_mem: where the non-secure pool starts) */
#define CP_NONPIXEL_START       0x01000000u
#define CP_NONPIXEL_SIZE        0x24800000u
#define LOAD_CHUNK              (64 * 1024)
#define WIMG_WCOMB              0x6u    /* VM_WIMG_WCOMB (osfmk/arm/memory_types.h) */

/* the application processors' SMMU: read only here */
#define SMMU_BASE               0x15000000u
#define SMMU_SMR(i)             (0x800u + 4 * (i))
#define SMMU_S2CR(i)            (0xc00u + 4 * (i))

struct branch {
	const char *name;
	uint32_t offset;
	bool voted;             /* BRANCH_VOTED in videocc-sdmmagpie.c: no CLK_OFF wait when it is turned off */
};

/* turned on in this order, off in the opposite one; the CVP's (mvs1_axi 0xa0c, mvs1_core 0x8d0) are left alone */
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
	loader_log_line(line);  /* (whole under the log's lock: the hex lines are not split by other output) */
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, 1000 * 1000);
}

/*
 * A bandwidth vote through sm7150_rpmh.c, made again while another driver holds its lock (EBUSY: a second at most):
 * MM2/MM3 for the core (0 takes it back), or the crypto engine's path that TrustZone's PAS calls need (CE0/SN11/SN0).
 */
static int
vote(bool crypto, uint32_t value)
{
	int error = EBUSY;

	for (int tries = 0; tries < 20 && error == EBUSY; tries++) {
		if (tries != 0) {
			sleep_ms(50);
		}
		error = crypto ? hakios_rpmh_crypto_vote_video(value) : hakios_rpmh_bcm_votes(bcms, 2, value);
	}
	if (error != 0) {
		say("venus: %s vote %u: errno %d\n", crypto ? "crypto engine path" : "MM2/MM3", value, error);
	}
	return error;
}

/*
 * The crypto engine's path at its most around the PAS calls, then back to the least vote, as adsp.c's scm() does
 * (Linux's qcom_scm_bw_enable/disable): left at its most it holds the NoCs up for good (rail_release in sm7150_rpmh.c).
 */
static void
tz_bandwidth(bool on)
{
	(void)vote(true, on ? 0x3fff : 1);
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

/* venus_slow=1: name a step and give the live log 4 s to leave the phone, for a lockup that takes its last lines along */
static void
slow(const char *next)
{
	int on = 0;

	if (PE_parse_boot_argn("venus_slow", &on, sizeof(on)) && on != 0) {
		say("venus: slow: next, %s\n", next);
		for (int i = 0; i < 40; i++) {
			sleep_ms(100);
		}
	}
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
	(void)vote(false, 0);
	say("venus: powered off (gcc_video_ahb %#010x, gcc_video_axi %#010x)\n", rd(gcc + GCC_VIDEO_AHB), rd(gcc + GCC_VIDEO_AXI));
}

static bool
power_on(void)
{
	/*
	 * davinci (Mi 9T): Android bound only vidc1, allowed 200 MHz (android-dmesg.txt:591-593), so the iris clock is
	 * PLL0/2 = 192 MHz (L 0x14) whatever the efuse says (step 1 prints it); the faster L 0x19 (240 MHz) is not used.
	 */
	uint32_t l = 0x14;
	bool axi;

	if (vote(false, BCM_ON_VOTE) != 0) {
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
	slow("the PLL and the GDSCs");
	if (!pll_on(l) || !iris_clock(1, 3) || !gdsc_on(GDSC_MVSC, "mvsc") || !gdsc_on(GDSC_MVS0, "mvs0") ||
	    (!axi && !gcc_clock_on(GCC_VIDEO_AXI, "gcc_video_axi", false))) {
		power_off();
		return false;
	}
	slow("the branch clocks");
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
	slow("the first read of the core");
	say("venus: POWERED: the wrapper's HW version %#010x\n", rd(core + WRAP_HW_VERSION));
	return true;
}

/* ---- step 3: the firmware, through TrustZone ---- */

struct elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static bool fw_running;         /* TrustZone holds the image and may have started it: PAS shutdown before power off */

static int
pas(const char *what, uint64_t command, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third)
{
	uint64_t answer = ~0ull;
	int status = hakios_scm_call(SCM_64 | SCM_SIP | command, arguments, first, second, third, &answer);

	say("venus: TrustZone %s: %d, answer %#llx\n", what, status, answer);
	return status != 0 ? status : (int)answer;
}

/* bytes into the carveout (zeros when data is NULL), a write-combined window at a time */
static bool
fw_write(uint64_t offset, const uint8_t *data, uint64_t length)
{
	while (length != 0) {
		uint64_t phys = FW_MEMORY + offset, base = phys & ~(uint64_t)PAGE_MASK;
		uint64_t n = MIN(MIN(length, (uint64_t)LOAD_CHUNK), base + LOAD_CHUNK - phys);
		volatile uint8_t *window;

		if (offset + length > FW_SIZE) {
			return false;
		}
		window = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)base, LOAD_CHUNK, WIMG_WCOMB);
		if (window == NULL) {
			return false;
		}
		for (uint64_t b = 0; b < n; b++) {
			window[phys - base + b] = data != NULL ? data[b] : 0;
		}
		ml_io_unmap((vm_offset_t)window, LOAD_CHUNK);
		offset += n;
		length -= n;
		if (data != NULL) {
			data += n;
		}
	}
	return true;
}

static void
core_status(const char *when)
{
	if (!core_ok()) {
		say("venus: %s: the core not read (a clock or GDSC is off)\n", when);
		return;
	}
	say("venus: %s: CTRL_STATUS %#010x, VERSION_INFO %#010x, CPU_STATUS %#010x, INTR_STATUS %#010x\n", when,
	    rd(core + CTRL_STATUS), rd(core + VERSION_INFO), rd(core + WRAP_CPU_STATUS), rd(core + WRAP_INTR_STATUS));
}

/*
 * TrustZone gives the image up; only with the power on (collapsing under a live core hangs the bus). fw_running is
 * cleared only when TrustZone said the shutdown was done (0, as every run so far): a refused one leaves the image
 * TrustZone's, and so the power on (the callers power off only when !fw_running).
 */
static void
fw_stop(void)
{
	int status;

	if (!fw_running) {
		return;
	}
	if (!core_ok()) {
		say("venus: STOP: the firmware may run and the power is not all on: left as it is\n");
		return;
	}
	tz_bandwidth(true);
	status = pas("shutdown", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_VENUS, 0, 0);
	tz_bandwidth(false);
	if (status != 0) {
		say("venus: STOP: TrustZone did not shut the firmware down (%d): the power is left on\n", status);
		return;
	}
	fw_running = false;
}

static bool
fw_load(void)
{
	uint64_t mdt_size = 0, low = ~0ull, high = 0, total = 0;
	const uint8_t *mdt = hakios_image_file("fw", "venus.mdt", &mdt_size, NULL);
	const struct elf32_phdr *ph;
	uint32_t count;
	bool relocatable = false;
	vm_offset_t header = 0;
	vm_size_t header_size;
	int status;

	if (mdt == NULL || mdt_size < 52 || memcmp(mdt, "\177ELF\1", 5) != 0) {
		say("venus: no venus.mdt in the image's fw/ (ios27/extract-firmware.sh)\n");
		return false;
	}
	count = mdt[44] | mdt[45] << 8;
	if (count < 2 || count > 32 || 52 + 32ull * count > mdt_size) {
		say("venus: venus.mdt has %u segments: not an image\n", count);
		return false;
	}
	ph = (const struct elf32_phdr *)(mdt + 52);
	for (uint32_t i = 0; i < count; i++) {
		if (ph[i].type != 1 || ph[i].memsz == 0 || (ph[i].flags & (7u << 24)) == MDT_TYPE_HASH) {
			continue;
		}
		relocatable |= (ph[i].flags & MDT_RELOC) != 0;
		low = MIN(low, (uint64_t)ph[i].paddr);
		high = MAX(high, (uint64_t)ph[i].paddr + ph[i].memsz);
	}
	if (low >= high || high - low > FW_SIZE || (!relocatable && (low < FW_MEMORY || high > FW_MEMORY + FW_SIZE))) {
		say("venus: the image (%#llx-%#llx, %s) does not fit the carveout %#llx+%#llx\n", low, high,
		    relocatable ? "relocatable" : "fixed", FW_MEMORY, FW_SIZE);
		return false;
	}
	say("venus: venus.mdt: %u segments, %#llx-%#llx, %s\n", count, low, high, relocatable ? "relocatable" : "fixed");
	/* the header goes to TrustZone by its physical address: one run of pages */
	header_size = round_page(mdt_size);
	if (kmem_alloc_contig(kernel_map, &header, header_size, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)header, mdt, (size_t)mdt_size);
	if (!core_ok()) {
		say("venus: STOP: a clock or GDSC went off before the load\n");
		kmem_free(kernel_map, header, header_size);
		return false;
	}
	/* clock_config_on_enable_vpu5: part of downstream's power on before the load */
	wr(core + WRAP_CPU_CGCDIS, 0);
	wr(core + WRAP_CPU_CLKCFG, 0);
	(void)pas("is PAS 9 supported", SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, PAS_VENUS, 0, 0);
	status = pas("the header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_VENUS, kvtophys(header), 0);
	kmem_free(kernel_map, header, header_size);
	if (status != 0) {
		return false;
	}
	fw_running = true;      /* (TrustZone holds the header: shut down from here on) */
	if (relocatable && pas("the place", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_VENUS, FW_MEMORY, FW_SIZE) != 0) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint64_t at = relocatable ? ph[i].paddr - low : ph[i].paddr - FW_MEMORY, size = 0;
		const uint8_t *data;
		char name[16];

		if (ph[i].type != 1 || ph[i].memsz == 0 || (ph[i].flags & (7u << 24)) == MDT_TYPE_HASH) {
			continue;
		}
		if (ph[i].filesz != 0) {
			snprintf(name, sizeof(name), "venus.b%02u", i);
			data = hakios_image_file("fw", name, &size, NULL);
			if (data == NULL || size < ph[i].filesz || !fw_write(at, data, ph[i].filesz)) {
				say("venus: %s missing, short or not written\n", name);
				return false;
			}
			total += ph[i].filesz;
		}
		if (ph[i].memsz > ph[i].filesz && !fw_write(at + ph[i].filesz, NULL, ph[i].memsz - ph[i].filesz)) {
			return false;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	say("venus: %llu bytes loaded at %#llx\n", total, FW_MEMORY);
	if (!core_ok()) {       /* authenticating and starting it unpowered resets the phone */
		say("venus: STOP: a clock or GDSC went off before the start\n");
		return false;
	}
	if (pas("authenticate and start", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_VENUS, 0, 0) != 0) {
		return false;
	}
	{
		uint64_t answer = ~0ull;

		status = hakios_scm_call4(SCM_64 | SCM_SIP | SCM_MP_VIDEO_VAR, 4, 0, CP_SIZE, CP_NONPIXEL_START, CP_NONPIXEL_SIZE,
		    &answer);
		say("venus: TrustZone video memory protection (0, %#x, %#x, %#x): %d, answer %#llx\n", CP_SIZE, CP_NONPIXEL_START,
		    CP_NONPIXEL_SIZE, status, answer);
		if (status != 0) {
			return false;
		}
	}
	say("venus: TRUSTZONE HAS AUTHENTICATED AND STARTED THE VIDEO FIRMWARE\n");
	return true;
}

/* the load and start with the crypto engine's path voted up, down again whatever came of it */
static bool
fw_start(void)
{
	bool ok;

	tz_bandwidth(true);
	ok = fw_load();
	tz_bandwidth(false);
	return ok;
}

/* ---- step 4: the HFI queues and SYS_INIT ---- */

static struct hakios_smmu_space *space;
static void say_codecs(void);
static uint32_t codec_dec_mask, codec_enc_mask;         /* what the firmware decodes and encodes (SYS_INIT_DONE), 0: not known */
static volatile uint32_t *qb;           /* the queue block, write-combined */
static uint64_t qb_pa;
static uint32_t pkt[1024];

static uint32_t
q_iova(uint32_t offset)
{
	return (uint32_t)(IOVA_BASE + offset);
}

static volatile uint32_t *
q_hdr(unsigned i)
{
	return qb + (QHDR0 + QHDR_SIZE * i) / 4;
}

static volatile uint32_t *
q_ring(unsigned i)
{
	return qb + (QTBL_SIZE + QSIZE * i) / 4;
}

static bool
q_write(const uint32_t *w)
{
	volatile uint32_t *h = q_hdr(0);
	uint32_t n = w[0] / 4, r = h[QH_READ / 4], wi = h[QH_WRITE / 4], room;

	if (n == 0 || r >= QWORDS || wi >= QWORDS) {
		say("venus: the command queue is broken (read %u, write %u)\n", r, wi);
		return false;
	}
	room = wi >= r ? QWORDS - (wi - r) : r - wi;
	if (room <= n) {
		say("venus: the command queue is full\n");
		return false;
	}
	for (uint32_t k = 0; k < n; k++) {
		q_ring(0)[(wi + k) % QWORDS] = w[k];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	h[QH_WRITE / 4] = (wi + n) % QWORDS;
	__asm__ volatile ("dsb sy" ::: "memory");
	if (h[QH_RX_REQ / 4] == 1 && core_ok()) {       /* the doorbell, only if the firmware asked for one */
		wr(core + IC_SOFTINT, SOFTINT_H2A);
	}
	return true;
}

/* one packet of queue i (1 messages, 2 debug) into pkt: its words, 0 when empty, -1 when broken */
static int
q_read(unsigned i)
{
	volatile uint32_t *h = q_hdr(i);
	uint32_t r = h[QH_READ / 4], wi = h[QH_WRITE / 4], size, n;

	if (r == wi) {
		h[QH_RX_REQ / 4] = i == 1;
		__asm__ volatile ("dsb sy" ::: "memory");       /* (asked for the interrupt, then looked: as __read_queue) */
		wi = h[QH_WRITE / 4];
		if (r == wi) {
			return 0;
		}
	}
	__asm__ volatile ("dmb sy" ::: "memory");       /* (the packet not before its index) */
	if (r >= QWORDS || wi >= QWORDS) {
		return -1;
	}
	size = q_ring(i)[r];
	n = size / 4;
	/* (a size and a type at least, and no more than the firmware has finished writing) */
	if (n < 2 || n > sizeof(pkt) / 4 || n > (wi + QWORDS - r) % QWORDS) {
		h[QH_READ / 4] = wi;
		return -1;
	}
	for (uint32_t k = 0; k < n; k++) {
		pkt[k] = q_ring(i)[(r + k) % QWORDS];
	}
	h[QH_RX_REQ / 4] = (r + n) % QWORDS != wi ? 0 : (i == 1);
	h[QH_READ / 4] = (r + n) % QWORDS;
	return (int)n;
}

static void
say_debug(int n)
{
	char text[200];
	size_t len;

	if (pkt[1] != HFI_MSG_SYS_DEBUG || n <= 6) {
		say("venus: debug packet %#x (%u bytes)\n", pkt[1], pkt[0]);
		return;
	}
	len = MIN((size_t)pkt[3], MIN(sizeof(text) - 1, 4u * (size_t)n - 24));
	memcpy(text, &pkt[6], len);
	text[len] = 0;
	for (size_t k = 0; k < len && text[k] != 0; k++) {
		if (text[k] < 0x20 || text[k] > 0x7e) {
			text[k] = ' ';
		}
	}
	say("venus: firmware: %s\n", text);
}

static void
say_sfr(void)
{
	char text[160];
	uint32_t size = qb[SFR_OFF / 4];

	memcpy(text, (const void *)(qb + SFR_OFF / 4 + 1), sizeof(text) - 1);
	text[sizeof(text) - 1] = 0;
	for (size_t k = 0; k < sizeof(text) - 1 && text[k] != 0; k++) {
		if (text[k] < 0x20 || text[k] > 0x7e) {
			text[k] = ' ';
		}
	}
	say("venus: the firmware's failure record (%u): %s\n", size, text[0] ? text : "(empty)");
}

static void
say_fault(void)
{
	uint32_t fsr, gfsr, gfsynr1;
	uint64_t far;

	hakios_sm7150_smmu_space_fault(space, &fsr, &far, &gfsr, &gfsynr1);
	say("venus: SMMU: bank FSR %#x FAR %#llx, global FSR %#x SYNR1 %#x\n", fsr, far, gfsr, gfsynr1);
}

static void (*on_packet)(int n);       /* step 6: sees every message (buffers done, events) before the `want' check */
static bool stop_on_session_error;     /* the encoder test only: the decoder tolerates some (dec_packet) */

/*
 * The firmware's interrupt: it has written a message. As venus_hfi_isr/venus_hfi_core_work_handler: the handler only masks
 * the line and wakes the waiter, which clears the core's registers itself (the handler may run when the core is off) and
 * looks at the queues again. There is one waiter at a time (svc_lock, gVideoLock, or the boot test's thread).
 */
static bool irq_on;                             /* attached, and not given up */
static volatile bool irq_here;                  /* taken, masked, not yet cleared in the core */
static uint64_t irq_count;
static unsigned irq_missed, irq_missed_row;     /* messages found without it: in all, and since the last interrupt */
static bool core_dead;                          /* its watchdog has bitten: nothing more comes until it is started again */

static void
core_irq(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);
	irq_count++;
	irq_here = true;
	thread_wakeup((event_t)&irq_here);
}

/* before the firmware starts (each time: the register is lost with the power) */
static void
irq_start(void)
{
	static bool tried, attached;

	core_dead = false;
	irq_missed_row = 0;
	wr(core + WRAP_INTR_CLEAR, rd(core + WRAP_INTR_STATUS));
	wr(core + WRAP_INTR_MASK, rd(core + WRAP_INTR_MASK) & ~INTR_OURS);
	if (!tried) {
		tried = true;
		attached = gic_v3_spi_attach(VENUS_IRQ_SPI + 32, false, core_irq, NULL) == KERN_SUCCESS;
		say("venus: the core's interrupt (SPI %u) %s\n", VENUS_IRQ_SPI, attached ? "wakes the waits" : "could not be attached: the waits look every ms");
	}
	irq_on = attached;      /* (given up for the last start, not for this one) */
	irq_here = true;        /* (the first wait lets the line through again: a dead core's stays masked) */
}

static uint64_t
ms_from_now(uint32_t ms)
{
	uint64_t t;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &t);
	return t;
}

/* the queues are empty: sleep until the firmware has written or `until' (mach time); the caller looks at them again */
static void
answer_wait(uint64_t until)
{
	if (!irq_on || !core_ok()) {
		sleep_ms(1);
		return;
	}
	if (irq_here) {         /* cleared, and the queues looked at once more: a message in between has no other interrupt */
		uint32_t status;

		irq_here = false;
		irq_missed_row = 0;
		status = rd(core + WRAP_INTR_STATUS);
		wr(core + CS_A2H_CLEAR, 1);
		wr(core + WRAP_INTR_CLEAR, status);
		(void)rd(core + WRAP_INTR_STATUS);      /* (the line is down before it is let through again) */
		__asm__ volatile ("dsb sy" ::: "memory");       /* (and before the queues are read: they are ordinary memory) */
		if (status & INTR_WATCHDOG) {           /* (left masked, as venus_hfi_core_work_handler does) */
			core_dead = true;
			say("venus: the firmware's watchdog has bitten (INTR_STATUS %#x)\n", status);
			say_sfr();
			return;
		}
		gic_v3_spi_unmask(VENUS_IRQ_SPI + 32);
		return;
	}
	assert_wait_deadline((event_t)&irq_here, THREAD_UNINT, MIN(until, ms_from_now(20)));
	if (irq_here || q_hdr(1)[QH_READ / 4] != q_hdr(1)[QH_WRITE / 4]) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	if (thread_block(THREAD_CONTINUE_NULL) != THREAD_TIMED_OUT || irq_here ||
	    q_hdr(1)[QH_READ / 4] == q_hdr(1)[QH_WRITE / 4]) {
		return;
	}
	sleep_ms(2);            /* (the message may have come just now, its interrupt a moment behind) */
	if (!irq_here) {
		irq_missed++;
		if (++irq_missed_row == 5) {
			irq_on = false;
			say("venus: 5 messages in a row came without the interrupt (%llu taken): the waits look every ms from here\n", irq_count);
		}
	}
}

/* the debug queue drained, then the message queue until a packet of type `want' (0: only drained) */
static bool
q_wait(uint32_t want, uint32_t ms)
{
	const uint64_t until = ms_from_now(ms);

	for (;;) {
		int n;

		while ((n = q_read(2)) > 0) {
			say_debug(n);
		}
		while ((n = q_read(1)) > 0) {
			if (pkt[1] == HFI_MSG_EVENT_NOTIFY && n > 3 && pkt[3] == 1) {
				say("venus: the firmware reports a system error (%#x %#x)\n", pkt[4], pkt[5]);
				say_sfr();
				return false;
			}
			if (on_packet != NULL) {
				on_packet(n);
			}
			/* A session error is a rejection, not an acknowledgement. Stop draining now. */
			if (stop_on_session_error && pkt[1] == HFI_MSG_EVENT_NOTIFY && n > 4 && pkt[3] == EV_SESSION_ERR) {
				/* In the run-1 payload 0x100e is HFI_ERR_SESSION_CMDSIZE; 0x1007 is detail. */
				say("venus: session packet rejected: error %#x detail %#x\n", pkt[4], n > 5 ? pkt[5] : 0);
				return false;
			}
			if (want != 0 && pkt[1] == want) {
				return true;
			}
			if (on_packet == NULL) {
				say("venus: message %#x (%u bytes)\n", pkt[1], pkt[0]);
			}
		}
		if (n < 0) {
			say("venus: a queue is broken\n");
			return false;
		}
		if (core_dead) {
			return false;
		}
		if (ms == 0 || mach_absolute_time() >= until) {
			if (want == 0) {
				return true;
			}
			break;
		}
		answer_wait(until);
	}
	say("venus: no message %#x in %u ms\n", want, ms);
	return false;
}

static bool
hfi_start(void)
{
	static const uint32_t sids[1] = { VIDEO_SIDS }, masks[1] = { VIDEO_SID_MASK };
	uint8_t *virt = NULL;
	uint32_t status = 0, waited;

	if (space == NULL) {
		space = hakios_sm7150_smmu_space(sids, masks, 1, IOVA_BASE, IOVA_SIZE);
	}
	if (space != NULL) {
		say("venus: SMMU context bank %d chosen for SIDs %#x/%#x, IOVA %#llx+%#llx\n", hakios_sm7150_smmu_space_bank(space),
		    VIDEO_SIDS, VIDEO_SID_MASK, (unsigned long long)IOVA_BASE, (unsigned long long)IOVA_SIZE);
	}
	if (qb == NULL) {
		qb_pa = hakios_lowdma_take(QSHARED, &virt);
		qb = (volatile uint32_t *)virt;
	}
	if (space == NULL || qb == NULL || !hakios_sm7150_smmu_space_map(space, IOVA_BASE, qb_pa, QSHARED)) {
		say("venus: no address space or no queue memory (space %s, queues %#llx)\n", space ? "made" : "NOT made", qb_pa);
		return false;
	}
	for (uint32_t k = 0; k < QSHARED / 4; k++) {
		qb[k] = 0;
	}
	/* __interface_queues_init: the table's header, then each queue's */
	qb[0] = 0;
	qb[1] = QTBL_SIZE;
	qb[2] = QHDR0;
	qb[3] = QHDR_SIZE;
	qb[4] = 3;
	qb[5] = 3;
	for (unsigned i = 0; i < 3; i++) {
		volatile uint32_t *h = q_hdr(i);

		h[0] = 1;                               /* status: active */
		h[1] = q_iova(QTBL_SIZE + QSIZE * i);   /* the queue's device address */
		h[2] = 0x01010000u | i;                 /* type */
		h[3] = QWORDS;
		h[6] = 1;                               /* rx watermark */
		h[7] = 1;                               /* tx watermark */
		h[8] = i == 2 ? 0 : 1;                  /* rx_req */
	}
	qb[SFR_OFF / 4] = SFR_SIZE;
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!core_ok()) {
		return false;
	}
	wr(core + UC_ADDR, q_iova(0));
	wr(core + UC_SIZE, QSHARED);
	wr(core + QTBL_ADDR, q_iova(0));
	wr(core + QTBL_INFO, 1);
	wr(core + SFR_ADDR, q_iova(SFR_OFF));
	wr(core + CS_DSP_QTBL_ADDR, q_iova(0));
	wr(core + CS_DSP_UC_ADDR, q_iova(0));
	wr(core + CS_DSP_UC_SIZE, QSHARED);
	irq_start();
	wr(core + CTRL_INIT, 1);
	for (waited = 0; waited < 1000; waited++) {
		status = rd(core + CTRL_STATUS);
		if (status & (ST_INIT | ST_ERROR)) {
			break;
		}
		sleep_ms(1);
	}
	say("venus: CTRL_STATUS %#010x after %u ms (queues at %#llx, seen at %#x)\n", status, waited, qb_pa, q_iova(0));
	if (!(status & ST_INIT) || (status & ST_ERROR)) {
		say_fault();
		say_sfr();
		return false;
	}
	{
		const uint32_t sys_init[3] = { 12, HFI_CMD_SYS_INIT, 1 };       /* HFI_VIDEO_ARCH_OX */
		const uint32_t version[4] = { 16, HFI_CMD_SYS_GET_PROPERTY, 1, HFI_PROPERTY_SYS_IMAGE_VERSION };

		if (!q_write(sys_init) || !q_wait(HFI_MSG_SYS_INIT_DONE, 1000)) {
			say_fault();
			say_sfr();
			return false;
		}
		say("venus: SYS_INIT done: error %#x, %u properties\n", pkt[2], pkt[3]);
		if (pkt[2] != 0) {
			return false;
		}
		say_codecs();
		if (q_write(version) && q_wait(HFI_MSG_SYS_PROPERTY_INFO, 1000) && pkt[0] >= 16 + 128) {
			char text[129];

			memcpy(text, &pkt[4], 128);
			text[128] = 0;
			for (int k = 0; k < 128 && text[k] != 0; k++) {
				if (text[k] < 0x20 || text[k] > 0x7e) {
					text[k] = ' ';
				}
			}
			say("venus: THE FIRMWARE ANSWERS: image version \"%s\"\n", text);
		}
		(void)q_wait(0, 50);
	}
	return true;
}

/*
 * The codec masks of SYS_INIT_DONE (decides what the block can do on this SKU): the properties start at pkt[4], the first
 * one normally HFI_PROPERTY_PARAM_CODEC_SUPPORTED (as mainline's hfi_parser.c walks them). Their sizes vary, so anything
 * but a first-word match is a scan for the id and said so. Bits: H.264 0x2, VP8 0x1000, HEVC 0x2000, VP9 0x4000 (decode
 * and encode masks separately; MPEG2 0x8, VC1 0x20...). Read only; the raw first words are printed as the ground truth.
 */
static void
say_codecs(void)
{
	uint32_t n = MIN(pkt[0] / 4, (uint32_t)(sizeof(pkt) / sizeof(pkt[0])));
	uint32_t at = 0, sessions = 0;
	bool have_sessions = false;

	say("venus: SYS_INIT_DONE words: %#x %#x %#x %#x %#x %#x %#x %#x (of %u)\n", pkt[4], pkt[5], pkt[6], pkt[7], pkt[8],
	    pkt[9], pkt[10], pkt[11], n);
	for (uint32_t i = 4; i + 2 < n; i++) {
		if (pkt[i] == HFI_PROPERTY_PARAM_CODEC_SUPPORTED) {
			at = i;
			break;
		}
	}
	if (at == 0) {
		say("venus: codecs: property %#x not in the answer\n", HFI_PROPERTY_PARAM_CODEC_SUPPORTED);
		return;
	}
	for (uint32_t i = at + 3; i + 1 < n; i++) {
		if (pkt[i] == HFI_PROPERTY_PARAM_MAX_SESSIONS_SUPPORTED) {
			sessions = pkt[i + 1];
			have_sessions = true;
			break;
		}
	}
	if (at == 4) {
		codec_dec_mask = pkt[at + 1];   /* (only from the layout that is verified) */
		codec_enc_mask = pkt[at + 2];
	}
	say("venus: codecs: decode %#x, encode %#x, max sessions %u%s%s\n", pkt[at + 1], pkt[at + 2], sessions,
	    have_sessions ? "" : " (property not found)", at == 4 ? "" : " (found by scan, not first: layout unverified)");
}

/* ---- step 5: a decoder session opened and closed ---- */

static bool
session_test(void)
{
	const uint32_t init[5] = { 20, HFI_CMD_SYS_SESSION_INIT, SESSION_ID, HFI_DOMAIN_DECODER, HFI_CODEC_H264 };
	const uint32_t end[3] = { 12, HFI_CMD_SYS_SESSION_END, SESSION_ID };

	if (!q_write(init) || !q_wait(HFI_MSG_SYS_SESSION_INIT_DONE, 1000)) {
		return false;
	}
	say("venus: SESSION_INIT done: session %#x, error %#x\n", pkt[2], pkt[3]);
	if (pkt[3] != 0) {
		return false;
	}
	if (!q_write(end) || !q_wait(HFI_MSG_SYS_SESSION_END_DONE, 1000)) {
		return false;
	}
	say("venus: SESSION_END done: session %#x, error %#x\n", pkt[2], pkt[0] >= 16 ? pkt[3] : 0);
	(void)q_wait(0, 50);
	return pkt[0] < 16 || pkt[3] == 0;
}

/* ---- step 6: decode an H.264 clip (venus-test.h264 in the image's fw/), each frame's luma CRC said ---- */

#define S_SET_PROP              0x11001u
#define S_SET_BUFS              0x11002u
#define S_LOAD_RES              0x211001u
#define S_START                 0x211002u
#define S_STOP                  0x211003u
#define S_ETB                   0x211004u
#define S_FTB                   0x211005u
#define S_FLUSH                 0x211008u
#define S_GET_PROP              0x211009u
#define S_REL_BUFS              0x21100bu
#define S_REL_RES               0x21100cu
#define S_CONTINUE              0x21100du
#define M_LOAD_DONE             0x221001u
#define M_START_DONE            0x221002u
#define M_STOP_DONE             0x221003u
#define M_FLUSH_DONE            0x221006u
#define M_EBD                   0x221007u
#define M_FBD                   0x221008u
#define M_PROP_INFO             0x221009u
#define M_RELRES_DONE           0x22100au
#define M_RELBUF_DONE           0x22100cu
#define P_FRAME_SIZE            0x1001u
#define P_FMT_SEL               0x1003u
#define P_WORK_MODE             0x1015u
#define P_WORK_ROUTE            0x1017u
#define P_MULTI_STREAM          0x1003001u
#define P_OUTPUT_ORDER          0x1203005u      /* HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER (Linux venus hfi_helper.h) */
#define ORDER_DECODE            0x1000002u      /* HFI_OUTPUT_ORDER_DECODE */
#define P_BUF_COUNT             0x201001u
#define P_BUF_SIZE_MIN          0x20100cu
#define P_BUF_REQ               0x202001u
#define P_CROP                  0x0700000eu
#define EV_SEQ_CHANGED          0x1000003u
#define EV_INSUFFICIENT         0x1000002u
#define EV_RELEASE_REF          0x1000006u
#define B_INPUT                 1u
#define B_OUTPUT                2u
#define B_OUTPUT2               3u
#define F_EOS                   0x1u
#define F_EOF                   0x10u
#define F_READONLY              0x200u
#define F_DROP                  0x20000000u
#define FLUSH_OUTPUT            0x1000002u
#define FLUSH_ALL               0x1000004u
#define CF_NV12                 2u
#define CF_NV12_UBWC            0x8002u
#define ERR_SCALE               0x1012u
#define ERR_UPSCALE             0x1013u
#define BUF_IOVA                (IOVA_BASE + 0x400000u)  /* the session's buffers, after the queues */
#define BUF_IOVA_END            (IOVA_BASE + IOVA_SIZE)
#define LENT_IOVA               (IOVA_BASE + 0x8000000u) /* lent surfaces (dc.zc), a slot each: the top 128 MiB */
#define TAIL_BYTES              0x10000u        /* shown after a lent surface up to the size the core asked for */
#define SMMU_PG                 0x1000u         /* the SMMU's page (the kernel's is 16 KiB): a lent surface's grain */
#define MEMS                    160
#define READY                   32
#define TEST_W                  320u            /* venus-test.h264: ffmpeg testsrc 320x240, 10 frames, baseline */
#define TEST_H                  240u

struct vb {
	uint32_t iova, size;
	bool fw;                /* the firmware holds it */
};

static struct {
	uint32_t w, h, ystride, yscan, rw, rh, rcount, top, err, codec;     /* codec: an HFI_CODEC_ */
	uint32_t req[16][8];
	int nreq, nin, ndpb, nopb, nintl, frames, want, reconfig;
	int out_mark;           /* mems[] from here on: the output buffers, given back at a reconfiguration */
	struct vb in[8], dpb[32], opb[32], intl[16];
	uint32_t intl_type[16];
	bool eos, hold, stopping, started, service;
	struct { uint32_t iova; uint64_t tag; uint32_t flags; } ready[READY];  /* service: decoded, not yet taken */
	int nready;
	/*
	 * zc: the NV12 outputs are not ours but surfaces of VideoToolbox's pool the client lends (hakios_venus_lend), which
	 * the core writes itself; opb[i] is then lent surface i: its id, its pixels in the kernel, its slot of the space.
	 * Ones the core gave back unwritten for good (a reconfiguration) wait in `empty' to be given back to the client.
	 */
	bool zc;
	uint32_t opb_size, opb_want, slot_bytes, nslots, slots, tail_iova;
	uint32_t lent_sid[32], lent_slot[32];
	vm_offset_t lent_va[32];
	uint32_t empty[64];
	int nempty;
} dc;

/*
 * The session's buffers: wired kernel memory, shown to the core page by page in the space after the queues (they need
 * be neither contiguous nor below 4 GiB behind the SMMU; the loader's low memory is kept for what does). The core does
 * not snoop this processor's caches: what the processor wrote is pushed out before the core reads it (bclean), and
 * what the core wrote is read after the cache's copy is thrown away (the same flush). All given back at a session's end.
 */
extern void flush_dcache64(uint64_t addr, unsigned count, int phys);
static struct { vm_offset_t va; uint32_t iova, size; } mems[MEMS];
static int nmems;
static uint32_t iova_next = BUF_IOVA;

static uint32_t
align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1) & ~(a - 1);
}

static uint32_t
balloc(uint32_t size)
{
	vm_offset_t va = 0;
	uint32_t iova = iova_next;

	size = (uint32_t)round_page(size);
	if (size == 0 || nmems == MEMS || (uint64_t)iova + size > (dc.zc ? LENT_IOVA : BUF_IOVA_END)) {
		say("venus: no room for a buffer of %u bytes (%d buffers, %u MiB used)\n", size, nmems,
		    (unsigned)((iova_next - BUF_IOVA) >> 20));
		return 0;
	}
	if (kmem_alloc(kernel_map, &va, size, KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("venus: no memory for a buffer of %u bytes\n", size);
		return 0;
	}
	flush_dcache64(va, size, 0);
	for (uint32_t o = 0; o < size;) {
		uint64_t pa = kvtophys(va + o);
		uint32_t run = PAGE_SIZE;

		while (o + run < size && kvtophys(va + o + run) == pa + run) {
			run += PAGE_SIZE;
		}
		if (pa == 0 || !hakios_sm7150_smmu_space_map(space, iova + o, pa, run)) {
			hakios_sm7150_smmu_space_unmap(space, iova, o);
			kmem_free(kernel_map, va, size);
			say("venus: a buffer could not be shown to the core\n");
			return 0;
		}
		o += run;
	}
	mems[nmems].va = va;
	mems[nmems].iova = iova;
	mems[nmems++].size = size;
	iova_next = iova + size;
	dc.top = iova_next - BUF_IOVA;
	return iova;
}

/* the buffers from `mark' on given back, the newest first (the space is handed out in order) */
static void
bfree_to(int mark)
{
	while (nmems > mark) {
		nmems--;
		hakios_sm7150_smmu_space_unmap(space, mems[nmems].iova, mems[nmems].size);
		kmem_free(kernel_map, mems[nmems].va, mems[nmems].size);
		iova_next = mems[nmems].iova;
	}
}

static void
bfree_all(void)
{
	bfree_to(0);
	iova_next = BUF_IOVA;
}

static uint8_t *
host(uint32_t iova)
{
	for (int i = 0; i < nmems; i++) {
		if (iova >= mems[i].iova && iova - mems[i].iova < mems[i].size) {
			return (uint8_t *)(mems[i].va + (iova - mems[i].iova));
		}
	}
	return NULL;
}

/* (both ways: written by the processor, pushed out; written by the core, the cache's stale copy thrown away) */
static void
bflush(uint32_t iova, uint32_t bytes)
{
	uint8_t *p = host(iova);

	if (p != NULL && bytes != 0) {
		flush_dcache64((uint64_t)(uintptr_t)p, bytes, 0);
	}
}

static bool
sess_cmd(uint32_t type)
{
	const uint32_t c[3] = { 12, type, SESSION_ID };

	return q_write(c);
}

static bool
set_prop(uint32_t prop, uint32_t a, uint32_t b, uint32_t c, unsigned nbody)
{
	uint32_t p[8], value[3] = { a, b, c };

	(void)venus_enc_property_packet(p, SESSION_ID, prop, value, nbody);

	if (!q_write(p) || !q_wait(0, 20)) {
		return false;
	}
	if (dc.err != 0) {
		say("venus: property %#x refused (%#x)\n", prop, dc.err);
		return false;
	}
	return true;
}

static bool
get_bufreq(void)
{
	const uint32_t g[5] = { 20, S_GET_PROP, SESSION_ID, 1, P_BUF_REQ };

	if (!q_write(g) || !q_wait(M_PROP_INFO, 1000) || pkt[0] < 20 + 32 || pkt[4] != P_BUF_REQ) {
		say("venus: no buffer requirements\n");
		return false;
	}
	dc.nreq = (int)MIN((pkt[0] - 20) / 32, 16u);
	for (int i = 0; i < dc.nreq; i++) {
		memcpy(dc.req[i], &pkt[5 + 8 * i], 32);
	}
	return true;
}

static uint32_t *
req_of(uint32_t type)
{
	for (int i = 0; i < dc.nreq; i++) {
		if (dc.req[i][0] == type) {
			return dc.req[i];
		}
	}
	return NULL;
}

static bool
buf_cmd(uint32_t type, uint32_t iova, uint32_t size, bool release)
{
	bool out = type == B_OUTPUT || type == B_OUTPUT2;
	const uint32_t p[10] = { out ? 40u : 36u, release ? S_REL_BUFS : S_SET_BUFS, SESSION_ID, type, size, 0,
		                 release ? 1u : size, 1, iova, 0 };

	return q_write(p);
}

static void
ftb(uint32_t stream, struct vb *b)
{
	const uint32_t p[11] = { 44, S_FTB, SESSION_ID, stream, 0, b->size, 0, b->iova, b->iova, 0, 0 };

	if (dc.stopping || dc.hold) {
		return;
	}
	b->fw = true;
	(void)q_write(p);
}

static void
ftb_all(void)
{
	for (int i = 0; i < dc.ndpb; i++) {
		if (!dc.dpb[i].fw) {
			ftb(0, &dc.dpb[i]);
		}
	}
	for (int i = 0; i < dc.nopb; i++) {
		if (!dc.opb[i].fw) {
			ftb(1, &dc.opb[i]);
		}
	}
}

static struct vb *
find_vb(struct vb *v, int n, uint32_t iova)
{
	for (int i = 0; i < n; i++) {
		if (v[i].iova == iova) {
			return &v[i];
		}
	}
	return NULL;
}

static uint32_t
crc32_of(const volatile uint8_t *p, uint32_t len, uint32_t crc)
{
	crc = ~crc;
	for (uint32_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

static void
frame_out(uint32_t iova, const uint32_t *f)
{
	const volatile uint8_t *y = host(iova);
	uint32_t crc = 0;

	bflush(iova, dc.ystride * dc.yscan);

	for (uint32_t row = 0; row < dc.h; row++) {
		crc = crc32_of(y + (size_t)row * dc.ystride, dc.w, crc);
	}
	say("venus: frame %d: %ux%u, flags %#x, filled %u, picture type %#x, luma crc32 %08x\n", dc.frames, f[15], f[16],
	    f[8], f[13], f[22], crc);
	dc.frames++;
}

static void
seq_changed(const uint32_t *p, int n)
{
	static const struct { uint32_t id, words; } sizes[] = {
		{ P_FRAME_SIZE, 3 }, { 0x1005, 2 }, { 0x1003007, 2 }, { 0x1003009, 1 }, { 0x100300b, 3 }, { 0x100300a, 1 },
		{ 0x1204004, 1 }, { P_BUF_REQ, 8 }, { P_CROP, 7 },
	};
	uint32_t count = p[5];
	int k = 6;

	dc.rw = dc.w;
	dc.rh = dc.h;
	dc.rcount = 0;
	while (count-- > 0 && k < n) {
		uint32_t id = p[k++], words = 0;

		for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			if (sizes[i].id == id) {
				words = sizes[i].words;
			}
		}
		if (words == 0 || k + (int)words > n) {
			break;
		}
		if (id == P_FRAME_SIZE) {
			dc.rw = p[k + 1];
			dc.rh = p[k + 2];
		} else if (id == P_BUF_REQ) {
			dc.rcount = p[k + 3];
		}
		k += (int)words;
	}
	say("venus: the stream says %ux%u, %u capture buffers at least\n", dc.rw, dc.rh, dc.rcount);
}

static void
dec_packet(int n)
{
	uint32_t p[64];

	memcpy(p, pkt, 4u * (unsigned)MIN(n, 64));
	if (p[1] == M_EBD && n >= 10) {
		struct vb *b = find_vb(dc.in, dc.nin, p[7]);

		if (b != NULL) {
			b->fw = false;
		}
		if (p[3] != 0) {
			say("venus: input %#x came back with error %#x\n", p[7], p[3]);
		}
	} else if (p[1] == M_FBD && n >= 25) {
		bool frame = p[3] == 1;
		struct vb *b = frame ? find_vb(dc.opb, dc.nopb, p[23]) : find_vb(dc.dpb, dc.ndpb, p[23]);

		if (b != NULL) {
			b->fw = false;
		}
		if (p[5] != 0) {
			say("venus: output %#x came back with error %#x\n", p[23], p[5]);
		}
		if (dc.service && frame && b != NULL && p[13] != 0 && !(p[8] & F_DROP) && dc.nready < READY) {
			dc.ready[dc.nready].iova = p[23];
			dc.ready[dc.nready].tag = ((uint64_t)p[6] << 32) | p[7];
			dc.ready[dc.nready++].flags = p[8];
			b->fw = true;   /* (ours until it is taken: not given back below) */
			b = NULL;
		} else if (!dc.service && frame && b != NULL && p[13] != 0 && !(p[8] & F_DROP) && dc.frames < dc.want &&
		    !dc.hold) {
			frame_out(p[23], p);    /* (step 6 only: a lent surface is not in host(), and the service never says frames) */
		}
		if (p[8] & F_EOS) {
			dc.eos = true;
		}
		if (b != NULL && !(p[8] & F_READONLY) && !dc.eos && dc.frames < dc.want) {
			ftb(frame ? 1 : 0, b);
		}
	} else if (p[1] == HFI_MSG_EVENT_NOTIFY && n >= 6) {
		if (p[3] == EV_SESSION_ERR) {
			say("venus: session error %#x (%#x)\n", p[4], p[5]);
			if (p[4] != ERR_SCALE && p[4] != ERR_UPSCALE) {
				dc.err = p[4];
			}
		} else if (p[3] == EV_SEQ_CHANGED) {
			say("venus: SEQUENCE_CHANGED (%s)\n", p[4] == EV_INSUFFICIENT ? "insufficient" : "sufficient");
			seq_changed(p, MIN(n, 64));
			dc.reconfig = p[4] == EV_INSUFFICIENT ? 2 : 1;
		} else if (p[3] == EV_RELEASE_REF && n >= 9) {
			struct vb *b = find_vb(dc.opb, dc.nopb, p[6]);

			if (b != NULL && !b->fw && !dc.eos && dc.frames < dc.want) {
				ftb(1, b);
			}
		} else {
			say("venus: event %#x (%#x %#x)\n", p[3], p[4], p[5]);
		}
	}
}

static void
nv12_layout(void)
{
	dc.ystride = align_up(dc.w, 128);
	dc.yscan = align_up(dc.h, 32);
}

/* ---- zero copy: the outputs are lent surfaces (dc.zc) ---- */

static void
lent_drop(int i, bool empty)
{
	hakios_sm7150_smmu_space_set(space, dc.opb[i].iova, ~0ull, dc.slot_bytes);
	dc.slots &= ~(1u << dc.lent_slot[i]);
	if (empty && dc.nempty < 64) {
		dc.empty[dc.nempty++] = dc.lent_sid[i];
	}
	dc.nopb--;
	dc.opb[i] = dc.opb[dc.nopb];
	dc.lent_sid[i] = dc.lent_sid[dc.nopb];
	dc.lent_slot[i] = dc.lent_slot[dc.nopb];
	dc.lent_va[i] = dc.lent_va[dc.nopb];
}

/* the core's output size and count, (again) at a start or a reconfiguration: every surface lent before is given back */
static bool
lent_layout(uint32_t size, uint32_t n, uint32_t dpb_size)
{
	while (dc.nopb > 0) {
		lent_drop(dc.nopb - 1, true);
	}
	hakios_sm7150_smmu_space_sync(space);
	if (dc.tail_iova == 0 && (dc.tail_iova = balloc(TAIL_BYTES)) == 0) {
		return false;
	}
	dc.opb_size = size;
	dc.opb_want = n;
	dc.slot_bytes = (uint32_t)round_page(size);
	dc.nslots = (uint32_t)MIN(32ull, (IOVA_BASE + IOVA_SIZE - LENT_IOVA) / dc.slot_bytes);
	say("venus: %d reference buffers of %u bytes; NV12 outputs of %u bytes lent by the client, %u of %u slots\n", dc.ndpb,
	    dpb_size, size, MIN(n, dc.nslots), dc.nslots);
	return dc.nslots > 0;
}

/* `bytes' of the kernel's wired memory at `va' (both of the SMMU's pages) shown to the core at `iova', of the lent ones;
 * the caller syncs */
static bool
lent_map(uint32_t iova, uint64_t va, uint32_t bytes)
{
	for (uint32_t o = 0; o < bytes;) {
		uint64_t pa = kvtophys((vm_offset_t)va + o);
		uint32_t run = SMMU_PG;

		while (o + run < bytes && kvtophys((vm_offset_t)va + o + run) == pa + run) {
			run += SMMU_PG;
		}
		if (pa == 0 || !hakios_sm7150_smmu_space_set(space, iova + o, pa, run)) {
			hakios_sm7150_smmu_space_set(space, iova, ~0ull, o);
			hakios_sm7150_smmu_space_sync(space);
			return false;
		}
		o += run;
	}
	return true;
}

/* ... and the rest of the `slot' bytes the core asked for: the tail, shared */
static void
tail_map(uint32_t iova, uint32_t mapped, uint32_t slot)
{
	for (uint32_t o = mapped; o < slot; o += SMMU_PG) {
		hakios_sm7150_smmu_space_set(space, iova + o, kvtophys((vm_offset_t)host(dc.tail_iova) + (o - mapped)), SMMU_PG);
	}
}

/*
 * A surface of the client's (BoardVideo.cpp) to decode into: its NV12 at `va' (`bytes' of it from there in the kernel,
 * wired), rows of `ystride' bytes, chroma `coff' bytes after. Shown to the core in a slot of its own and given to it;
 * held until hakios_venus_take() gives it back (or the session ends). ENOSPC: enough are lent; EINVAL: not the layout
 * the core writes.
 */
int hakios_venus_lend(uint32_t sid, uint64_t va, uint64_t bytes, uint32_t ystride, uint64_t coff);
int
hakios_venus_lend(uint32_t sid, uint64_t va, uint64_t bytes, uint32_t ystride, uint64_t coff)
{
	uint32_t need = dc.ystride * dc.yscan * 3 / 2, slot, iova, mapped;
	int i;

	if (!dc.service || !dc.started || !dc.zc) {
		return ENXIO;
	}
	if (dc.eos || dc.opb_size == 0 || dc.nopb >= (int)MIN(dc.opb_want, dc.nslots) || dc.nopb >= 32) {
		return ENOSPC;
	}
	mapped = (uint32_t)MIN((bytes + SMMU_PG - 1) & ~(uint64_t)(SMMU_PG - 1), (uint64_t)dc.slot_bytes);
	if ((va & (SMMU_PG - 1)) != 0 || ystride != dc.ystride || coff != (uint64_t)dc.ystride * dc.yscan || bytes < need ||
	    dc.slot_bytes - mapped > TAIL_BYTES) {
		say("venus: surface %u refused: at %#llx, %llu bytes, rows %u, chroma at +%llu; the core writes rows %u, chroma "
		    "at +%u, %u bytes, %u asked\n", sid, va & (SMMU_PG - 1), bytes, ystride, coff, dc.ystride, dc.ystride * dc.yscan,
		    need, dc.opb_size);
		return EINVAL;
	}
	for (slot = 0; slot < dc.nslots && (dc.slots & (1u << slot)); slot++) {
	}
	if (slot == dc.nslots) {
		return ENOSPC;
	}
	iova = LENT_IOVA + slot * dc.slot_bytes;
	if (!lent_map(iova, va, mapped)) {
		return EFAULT;
	}
	tail_map(iova, mapped, dc.slot_bytes);
	hakios_sm7150_smmu_space_sync(space);
	/* (nothing of the processor's may be written back over the core's frame: the zeros a new surface was made with) */
	flush_dcache64(va, need, 0);
	i = dc.nopb++;
	dc.opb[i] = (struct vb){ iova, dc.opb_size, false };
	dc.lent_sid[i] = sid;
	dc.lent_slot[i] = slot;
	dc.lent_va[i] = (vm_offset_t)va;
	dc.slots |= 1u << slot;
	ftb(1, &dc.opb[i]);
	return 0;
}

static bool
alloc_outputs(uint32_t count)
{
	uint32_t *ro = req_of(B_OUTPUT), *r2 = req_of(B_OUTPUT2), n, nd, size, need = dc.ystride * dc.yscan * 3 / 2;

	if (ro == NULL || r2 == NULL || ro[1] == 0 || r2[1] == 0) {
		say("venus: no requirement for the output buffers\n");
		return false;
	}
	n = MIN(MAX(MAX(count, r2[3]), r2[4]), 32u);
	nd = MIN(MAX(MAX(count, ro[3]), ro[4]), 32u);
	if (!set_prop(P_BUF_SIZE_MIN, B_OUTPUT, ro[1], 0, 2) || !set_prop(P_BUF_COUNT, B_OUTPUT, nd, nd, 3)) {
		return false;
	}
	dc.out_mark = nmems;
	dc.ndpb = 0;
	for (uint32_t i = 0; i < nd; i++) {
		uint32_t at = balloc(ro[1]);

		if (at == 0) {
			return false;
		}
		dc.dpb[dc.ndpb++] = (struct vb){ at, ro[1], false };
	}
	size = MAX(r2[1], need);
	if (!set_prop(P_BUF_SIZE_MIN, B_OUTPUT2, size, 0, 2) || !set_prop(P_BUF_COUNT, B_OUTPUT2, n, n, 3)) {
		return false;
	}
	if (dc.zc) {
		return lent_layout(size, n, ro[1]);
	}
	dc.nopb = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t at = balloc(size);

		if (at == 0) {
			return false;
		}
		dc.opb[dc.nopb++] = (struct vb){ at, size, false };
	}
	say("venus: %d reference buffers of %u bytes, %d NV12 outputs of %u bytes\n", dc.ndpb, ro[1], dc.nopb, size);
	return true;
}

/*
 * The old outputs given back before the new ones are made (as Linux venus's vdec_stop_capture: flush, then
 * venus_helper_free_dpb_bufs): without it a 1080p session's arena is taken twice. Kept, as before, when one is still
 * marked the core's after the flush (one returned READONLY is not: freed too, the SMMU unmap contains a late use).
 */
static void
free_outputs(void)
{
	for (int i = 0; i < dc.ndpb; i++) {
		if (dc.dpb[i].fw) {
			say("venus: a reference buffer still the core's after the flush: the old outputs kept\n");
			return;
		}
	}
	for (int i = 0; i < dc.nopb; i++) {
		if (dc.opb[i].fw) {
			say("venus: an output still the core's after the flush: the old outputs kept\n");
			return;
		}
	}
	while (dc.zc && dc.nopb > 0) {
		lent_drop(dc.nopb - 1, true);
	}
	hakios_sm7150_smmu_space_sync(space);
	bfree_to(dc.out_mark);
	dc.ndpb = dc.nopb = 0;
	dc.tail_iova = 0;       /* (made after the reference buffers: gone with them) */
}

static bool
reconfig(void)
{
	int kind = dc.reconfig;
	const uint32_t flush[4] = { 16, S_FLUSH, SESSION_ID, FLUSH_OUTPUT };

	dc.reconfig = 0;
	if (kind == 1) {
		if (!sess_cmd(S_CONTINUE)) {
			return false;
		}
		ftb_all();
		return true;
	}
	dc.hold = true;
	if (!q_write(flush) || !q_wait(M_FLUSH_DONE, 1000)) {
		return false;
	}
	/* (frames not yet taken are of the outputs about to be replaced: dropped, their buffers given back with the rest --
	 * lent ones as unwritten -- so that no later take finds a stale address, perhaps a new surface's slot) */
	for (int i = 0; i < dc.nready; i++) {
		struct vb *b = find_vb(dc.opb, dc.nopb, dc.ready[i].iova);

		if (b != NULL) {
			b->fw = false;  /* (ours, not the core's: else free_outputs keeps every buffer) */
		}
	}
	dc.nready = 0;
	if (dc.rw != dc.w || dc.rh != dc.h) {
		dc.w = dc.rw;
		dc.h = dc.rh;
		nv12_layout();
	}
	free_outputs();
	if (!set_prop(P_FRAME_SIZE, B_OUTPUT2, dc.w, dc.h, 3) || !get_bufreq() || !alloc_outputs(MAX(dc.rcount, 8u))) {
		return false;
	}
	dc.hold = false;
	ftb_all();
	return sess_cmd(S_CONTINUE);
}

static bool
dec_start(void)
{
	static const uint32_t internal[] = { 6, 7, 8, 4, 5 };       /* scratch, scratch_1, scratch_2, persist, persist_1 */
	const uint32_t init[5] = { 20, HFI_CMD_SYS_SESSION_INIT, SESSION_ID, HFI_DOMAIN_DECODER, dc.codec };
	uint32_t *ri, nin, isz;

	if (!q_write(init) || !q_wait(HFI_MSG_SYS_SESSION_INIT_DONE, 1000) || pkt[3] != 0) {
		return false;
	}
	on_packet = dec_packet;
	if (!set_prop(P_FRAME_SIZE, B_INPUT, dc.w, dc.h, 3) || !set_prop(P_FMT_SEL, B_OUTPUT, CF_NV12_UBWC, 0, 2) ||
	    !set_prop(P_MULTI_STREAM, B_OUTPUT2, 1, 0, 2) || !set_prop(P_MULTI_STREAM, B_OUTPUT, 0, 0, 2) ||
	    !set_prop(P_FRAME_SIZE, B_OUTPUT2, dc.w, dc.h, 3) || !set_prop(P_FMT_SEL, B_OUTPUT2, CF_NV12, 0, 2) || !get_bufreq()) {
		return false;
	}
	/* VideoToolbox: frames in the order they were decoded, each before its sample's decode returns (as Apple's
	 * decoders give them; a player orders them for display by their times). The test keeps the display order. */
	if (dc.service && !set_prop(P_OUTPUT_ORDER, ORDER_DECODE, 0, 0, 1)) {
		return false;
	}
	ri = req_of(B_INPUT);
	nin = MIN(ri != NULL && ri[5] > 4 ? ri[5] : 4u, 8u);
	if (!set_prop(P_BUF_COUNT, B_INPUT, nin, nin, 3) || !set_prop(P_WORK_MODE, dc.w * dc.h <= 1280 * 720 ? 1 : 2, 0, 0, 1) ||
	    !set_prop(P_WORK_ROUTE, 2, 0, 0, 1) || !get_bufreq()) {
		return false;
	}
	for (unsigned t = 0; t < 5; t++) {
		uint32_t *r = req_of(internal[t]), count = r != NULL ? (r[5] != 0 ? r[5] : r[3]) : 0;

		for (uint32_t i = 0; r != NULL && r[1] != 0 && i < count && dc.nintl < 16; i++) {
			uint32_t at = balloc(r[1]);

			if (at == 0 || !buf_cmd(internal[t], at, r[1], false)) {
				return false;
			}
			dc.intl[dc.nintl] = (struct vb){ at, r[1], true };
			dc.intl_type[dc.nintl++] = internal[t];
		}
	}
	if (!q_wait(0, 20) || dc.err != 0) {
		return false;
	}
	ri = req_of(B_INPUT);
	isz = align_up(ri != NULL && ri[1] != 0 ? ri[1] : 0x100000, 0x1000);
	for (dc.nin = 0; dc.nin < (int)nin; dc.nin++) {
		uint32_t at = balloc(isz);

		if (at == 0) {
			return false;
		}
		dc.in[dc.nin] = (struct vb){ at, isz, false };
	}
	if (!alloc_outputs(8)) {
		return false;
	}
	say("venus: %u inputs of %u bytes, %d internal buffers; %u KiB of the arena used\n", nin, isz, dc.nintl, dc.top >> 10);
	if (!sess_cmd(S_LOAD_RES) || !q_wait(M_LOAD_DONE, 1000) || !sess_cmd(S_START)) {
		return false;
	}
	dc.started = true;
	if (!q_wait(M_START_DONE, 1000)) {
		return false;
	}
	ftb_all();
	return true;
}

static bool etb_tagged(struct vb *b, uint32_t len, uint64_t tag, bool eos);

static bool
etb(const uint8_t *au, uint32_t len, int n, bool eos)
{
	struct vb *b = NULL;

	for (int i = 0; i < dc.nin && b == NULL; i++) {
		if (!dc.in[i].fw) {
			b = &dc.in[i];
		}
	}
	if (b == NULL || len > b->size) {
		return false;
	}
	if (len != 0) {
		memcpy(host(b->iova), au, len);
	}
	return etb_tagged(b, len, (uint64_t)n * 33333, eos);
}

/* the input buffer's first `len' bytes (written by the processor) to the core, with `tag' as its timestamp */
static bool
etb_tagged(struct vb *b, uint32_t len, uint64_t tag, bool eos)
{
	const uint32_t e[15] = { 60, S_ETB, SESSION_ID, (uint32_t)(tag >> 32), (uint32_t)tag, eos ? F_EOS : F_EOF, 0, 0, 0,
		                 b->size, eos ? 0 : len, 1, b->iova, 0, 0 };

	bflush(b->iova, len);
	__asm__ volatile ("dsb sy" ::: "memory");
	b->fw = true;
	return q_write(e);
}

static bool svc_dead;           /* the core stopped answering: a fresh one before the next session */

static void
dec_close(void)
{
	const uint32_t flush[4] = { 16, S_FLUSH, SESSION_ID, FLUSH_ALL };
	const uint32_t end[3] = { 12, HFI_CMD_SYS_SESSION_END, SESSION_ID };
	bool ok = true;

	dc.stopping = true;
	if (dc.started) {
		ok = q_write(flush) && q_wait(M_FLUSH_DONE, 1000);
		ok = ok && sess_cmd(S_STOP) && q_wait(M_STOP_DONE, 1000);
		ok = ok && sess_cmd(S_REL_RES) && q_wait(M_RELRES_DONE, 1000);
	}
	for (int i = dc.nintl; i-- > 0;) {
		ok = ok && buf_cmd(dc.intl_type[i], dc.intl[i].iova, dc.intl[i].size, true) && q_wait(M_RELBUF_DONE, 1000);
	}
	ok = ok && q_write(end) && q_wait(HFI_MSG_SYS_SESSION_END_DONE, 1000);
	svc_dead |= !ok;        /* (one unanswered step is enough: nothing more is waited for, and a fresh core comes before the next session) */
	on_packet = NULL;
	(void)q_wait(0, 50);
	say("venus: the session closed %s\n", ok ? "cleanly" : "with something unanswered");
}

/* where the next start code (00 00 01, or 00 00 00 01) begins at or after `from'; `size' when there is none */
static uint32_t
start_code(const uint8_t *d, uint32_t size, uint32_t from)
{
	for (uint32_t i = from; i + 2 < size; i++) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
			return (i > from && d[i - 1] == 0) ? i - 1 : i;
		}
	}
	return size;
}

/* the clip's access units: NAL units that are not slices go with the slice after them (one slice a frame) */
static uint32_t
next_au(const uint8_t *d, uint32_t size, uint32_t at)
{
	bool slice = false;

	for (uint32_t p = start_code(d, size, at); p < size;) {
		uint32_t h = p + (d[p + 2] == 1 ? 3 : 4), type;

		if (h >= size) {
			return size;
		}
		type = d[h] & 0x1f;
		if (slice) {
			return p;
		}
		slice = type == 1 || type == 5;
		p = start_code(d, size, h);
	}
	return size;
}

static bool
decode_test(void)
{
	uint64_t size = 0;
	const uint8_t *clip = hakios_image_file("fw", "venus-test.h264", &size, NULL);
	uint32_t at = 0;
	int sent = 0, idle = 0;
	bool eos_sent = false;

	if (clip == NULL || size == 0) {
		say("venus: no venus-test.h264 in the image's fw/\n");
		return false;
	}
	bfree_all();
	memset(&dc, 0, sizeof(dc));
	dc.w = TEST_W;
	dc.h = TEST_H;
	dc.codec = HFI_CODEC_H264;
	dc.want = 10;
	nv12_layout();
	if (!dec_start()) {
		say("venus: the decoder did not start\n");
		dec_close();
		bfree_all();
		return false;
	}
	while (dc.frames < dc.want && !dc.eos && dc.err == 0 && idle < 3000) {
		int before = dc.frames;

		if (dc.reconfig != 0 && !reconfig()) {
			break;
		}
		while (!dc.hold && at < size) {
			uint32_t end = next_au(clip, (uint32_t)size, at);

			if (!etb(clip + at, end - at, sent, false)) {
				break;
			}
			at = end;
			sent++;
		}
		if (!dc.hold && at >= size && !eos_sent && etb(NULL, 0, sent, true)) {
			eos_sent = true;
		}
		if (!q_wait(0, 5)) {
			break;
		}
		idle = dc.frames != before ? 0 : idle + 5;
	}
	say("venus: %d access units sent, %d frames out%s%s\n", sent, dc.frames, dc.eos ? ", end of stream" : "",
	    dc.err != 0 ? ", session error" : "");
	dec_close();
	bfree_all();
	return dc.frames == dc.want;
}

/*
 * ---- step 8: the encoder test. Ten synthetic 320x240 NV12 frames to H.264, then to HEVC; the streams are said in hex.
 * msm_vidc's sequence (msm_vidc.c start_streaming): properties, buffer counts, internal scratch buffers, LOAD, START.
 * Input and output buffers are not registered (dynamic mode, mainline helpers.c session_register_bufs) and the RECON
 * requirement (type 9) is the firmware's own business: msm_vidc only counts it (msm_vidc_common.c:5089). Messages are
 * read by q_wait, as in the other steps.
 */
#define ENC_W                   320u
#define ENC_H                   240u
#define ENC_STRIDE              384u            /* (nv12: the width to 128, the height to 32) */
#define ENC_SCAN                256u
#define ENC_FRAMES              10u
#define ENC_INPUTS_MAX          8u
#define ENC_DUMP_MAX            0x8000u         /* a stream's bytes said in the log, at most */

static struct {
	uint32_t total, crc, dumped, out_size;
	unsigned done;
	bool eos;
	uint32_t in[ENC_INPUTS_MAX + 1];
	bool busy[ENC_INPUTS_MAX + 1];  /* the firmware's until its EBD */
	/* a session of VideoToolbox's (hakios_venus_enc_open): quiet, its outputs kept in `got' until they are copied out */
	bool service;
	struct venus_enc_cfg cfg;
	struct venus_enc_fbd got[ENC_INPUTS_MAX];
	unsigned ngot;
	uint32_t in_size;
	uint32_t level;                                 /* the stream says it */
	uint64_t frames, bytes, abs, copied, ts;        /* ts: the next picture's time, us */
} enc;
#define ENC_LENT                ENC_INPUTS_MAX  /* enc.in[]: the client's surface, shown at LENT_IOVA */

static bool
enc_ftb(uint32_t at)
{
	uint32_t p[11];

	venus_enc_ftb_packet(p, SESSION_ID, enc.out_size, at);
	return q_write(p);
}

static void
enc_dump(const uint8_t *p, uint32_t bytes)
{
	static const char hex[] = "0123456789abcdef";

	for (uint32_t o = 0; o < bytes && enc.dumped < ENC_DUMP_MAX; o += 32) {
		char line[65];
		uint32_t i, n = MIN(bytes - o, 32u);

		for (i = 0; i < n; i++) {
			line[2 * i] = hex[p[o + i] >> 4];
			line[2 * i + 1] = hex[p[o + i] & 15];
		}
		line[2 * n] = 0;
		say("venus: es %s\n", line);
		enc.dumped += n;
		if ((o & 0x3ff) == 0) {
			sleep_ms(2);    /* (not to outrun the log) */
		}
	}
}

static void
enc_packet(int n)
{
	struct venus_enc_fbd f;

	if (venus_enc_fbd_parse(pkt, (unsigned)n, &f)) {
		uint8_t *p = host(f.iova);

		if (f.error != 0) {
			say("venus: encoder output %#x came back with error %#x\n", f.iova, f.error);
		}
		if (enc.service) {
			if (f.error != 0) {
				dc.err = f.error;
			}
			if (p != NULL && !(f.flags & F_EOS) && enc.ngot < ENC_INPUTS_MAX) {
				enc.got[enc.ngot++] = f;
			}
			return;
		}
		if (p != NULL && f.filled != 0 && f.offset <= enc.out_size && f.filled <= enc.out_size - f.offset) {
			bflush(f.iova, enc.out_size);
			say("venus: encoded buffer: %u bytes, flags %#x, picture type %#x, crc32 %08x\n", f.filled, f.flags,
			    f.picture, crc32_of(p + f.offset, f.filled, 0));
			enc_dump(p + f.offset, f.filled);
			enc.crc = crc32_of(p + f.offset, f.filled, enc.crc);
			enc.total += f.filled;
			if (!(f.flags & 0x80u)) {       /* (HFI_BUFFERFLAG_CODECCONFIG: parameter sets alone are no frame) */
				enc.done++;
			}
		}
		if (f.flags & F_EOS) {
			enc.eos = true;
		} else if (p != NULL && enc.done < ENC_FRAMES) {
			(void)enc_ftb(f.iova);
		}
	} else if (pkt[1] == M_EBD) {
		if (n > 3 && pkt[3] != 0) {
			say("venus: encoder input came back with error %#x\n", pkt[3]);
			dc.err = pkt[3];
		}
		for (unsigned i = 0; n > 7 && i <= ENC_INPUTS_MAX; i++) {
			if (enc.in[i] == pkt[7]) {      /* (packet_buffer, vidc_hfi.h:602-615) */
				enc.busy[i] = false;
			}
		}
	} else if (pkt[1] != M_PROP_INFO) {
		if (!enc.service || pkt[1] == HFI_MSG_EVENT_NOTIFY) {
			say("venus: encoder reply");
			for (int i = 0; i < MIN(n, 16); i++) say(" %#x", pkt[i]);
			say("\n");
		}
		if (pkt[1] == HFI_MSG_EVENT_NOTIFY && n > 4 && pkt[3] == EV_SESSION_ERR) {
			dc.err = pkt[4];
		}
	}
}

/* one command and its answer (want 0: only a refusal would come): a refusal says what was refused, size, id and error */
static bool
enc_send(const uint32_t *p, const char *what, uint32_t want)
{
	/* (the test waits after each command, so a refusal names it; VideoToolbox's session does not: it shows at the next answer) */
	bool ok = q_write(p) && q_wait(want, want != 0 ? 1000 : enc.service ? 0 : 20);

	if (ok && dc.err == 0 && (want == 0 || pkt[0] < 16 || pkt[3] == 0)) {
		return true;
	}
	say("venus: encoder REFUSED at %s: packet %#x, %u bytes, id %#x, session error %#x, reply error %#x; words", what,
	    p[1], p[0], p[0] >= 16 ? p[p[1] == S_SET_PROP ? 4 : 3] : 0, dc.err, ok && want != 0 ? pkt[3] : 0);
	for (uint32_t i = 0; i < p[0] / 4; i++) say(" %#x", p[i]);
	say("\n");
	return false;
}

static bool
enc_property(const char *what, uint32_t id, const uint32_t *value, unsigned n)
{
	uint32_t p[8];

	(void)venus_enc_property_packet(p, SESSION_ID, id, value, n);
	return enc_send(p, what, 0);
}

/* the encoder stopped answering: what the queues, the SMMU, the failure record and, last, the core's registers say */
static void
enc_stall(void)
{
	volatile uint32_t *c = q_hdr(0), *m = q_hdr(1);

	say("venus: encoder stall: commands read %u write %u rx_req %u, messages read %u write %u\n", c[QH_READ / 4],
	    c[QH_WRITE / 4], c[QH_RX_REQ / 4], m[QH_READ / 4], m[QH_WRITE / 4]);
	say_fault();
	say_sfr();
	core_status("encoder stall");   /* (INTR_STATUS bit 4: the firmware's watchdog) */
}

/* a synthetic picture the host can make again: a diagonal ramp, a white square 24 pixels further on each frame */
static void
enc_picture(uint8_t *nv12, uint32_t frame)
{
	for (uint32_t y = 0; y < ENC_H; y++) {
		for (uint32_t x = 0; x < ENC_W; x++) {
			bool square = x - (16 + 24 * frame) < 48 && y - 96 < 48;

			nv12[y * ENC_STRIDE + x] = square ? 235 : (uint8_t)(32 + (x + y) / 4);
		}
	}
	for (uint32_t y = 0; y < ENC_H / 2; y++) {
		for (uint32_t x = 0; x < ENC_W; x += 2) {
			nv12[ENC_STRIDE * ENC_SCAN + y * ENC_STRIDE + x] = (uint8_t)(64 + x / 4);
			nv12[ENC_STRIDE * ENC_SCAN + y * ENC_STRIDE + x + 1] = 128;
		}
	}
}

/*
 * A session of `c' started, its output buffers the firmware's; *nin: how many input buffers it asks for, of enc.in_size
 * each. *opened: there is a session to end (enc_end), also when it failed.
 */
static bool
enc_start(const struct venus_enc_cfg *c, uint32_t *nin, bool *opened)
{
	static const uint32_t internal[] = { 6, 7, 8, 4, 5 };       /* scratch, scratch_1, scratch_2, persist, persist_1 */
	struct venus_enc_prop prop[VENUS_ENC_PROPS];
	uint32_t init[5], nout, *ri, *ro;
	const uint32_t need = align_up(c->w, 128) * align_up(c->h, 32) * 3 / 2;
	const uint32_t load[3] = { 12, S_LOAD_RES, SESSION_ID }, start[3] = { 12, S_START, SESSION_ID };

	*opened = false;
	on_packet = enc_packet;
	stop_on_session_error = true;
	pkt[1] = 0;             /* (an old answer is not this one's) */
	venus_enc_session_init(init, SESSION_ID, HFI_DOMAIN_ENCODER, c->hevc ? HFI_CODEC_HEVC : HFI_CODEC_H264);
	if (!enc_send(init, "session init", HFI_MSG_SYS_SESSION_INIT_DONE)) return false;
	*opened = true;
	/* {mode, model}, before the profile: the firmware dies on baseline with CABAC, on when nothing is said (host_driver.c:1490) */
	if (!c->hevc && !enc_property("entropy", 0x2005002u, c->profile == 1 ? (const uint32_t[]){ 1, 1 } /* CAVLC */ :
	    (const uint32_t[]){ 2, 1 } /* CABAC */, 2)) return false;
	venus_enc_props(prop, c);
	for (unsigned i = 0; i < VENUS_ENC_PROPS; i++) {
		if (!enc_property(prop[i].name, prop[i].id, prop[i].v, prop[i].n)) return false;
	}
	if (!get_bufreq() || (ri = req_of(B_INPUT)) == NULL || (ro = req_of(B_OUTPUT)) == NULL) return false;
	*nin = MIN(MAX(ri[5], 1u), ENC_INPUTS_MAX);
	nout = MIN(MAX(ro[5], 1u), ENC_INPUTS_MAX);
	{
		const uint32_t ci[3] = { B_INPUT, *nin, *nin }, co[3] = { B_OUTPUT, nout, nout };

		if (!enc_property("input buffer count", P_BUF_COUNT, ci, 3) ||
		    !enc_property("output buffer count", P_BUF_COUNT, co, 3) || !get_bufreq()) return false;
	}
	for (int i = 0; i < dc.nreq && !enc.service; i++) {
		const uint32_t *r = dc.req[i];

		say("venus: encoder requirement: type %u, %u bytes, count_min %u, count_min_host %u, actual %u, align %#x\n", r[0], r[1], r[3],
		    r[4], r[5], r[7]);
	}
	for (unsigned t = 0; t < sizeof(internal) / sizeof(internal[0]); t++) {
		uint32_t *r = req_of(internal[t]), count = r != NULL ? (r[5] != 0 ? r[5] : r[3]) : 0;

		for (uint32_t i = 0; r != NULL && r[1] != 0 && i < count; i++) {
			uint32_t at = balloc(r[1]);
			const uint32_t set[9] = { 36, S_SET_BUFS, SESSION_ID, internal[t], r[1], 0, r[1], 1, at };

			if (at == 0 || !enc_send(set, "set internal buffer", 0)) return false;
		}
	}
	ri = req_of(B_INPUT);
	ro = req_of(B_OUTPUT);
	if (ri == NULL || ro == NULL || ri[1] < need || ro[1] == 0) {
		say("venus: encoder: the buffer requirements are not the expected NV12 ones\n");
		return false;
	}
	enc.in_size = ri[1];
	enc.out_size = ro[1];
	if (!enc.service) slow("encoder load and start");
	if (!enc_send(load, "load resources", M_LOAD_DONE) || !enc_send(start, "start", M_START_DONE)) return false;
	for (unsigned i = 0; i < nout; i++) {
		uint32_t at = balloc(enc.out_size);

		if (at == 0 || !enc_ftb(at)) return false;
	}
	return true;
}

/* true: the firmware confirmed the session's end, so another may follow */
static bool
enc_end(void)
{
	const uint32_t flush[4] = { 16, S_FLUSH, SESSION_ID, FLUSH_ALL };
	const uint32_t stop[3] = { 12, S_STOP, SESSION_ID };
	const uint32_t rel[3] = { 12, S_REL_RES, SESSION_ID };
	const uint32_t end[3] = { 12, HFI_CMD_SYS_SESSION_END, SESSION_ID };

	stop_on_session_error = false;  /* (a late error must not end the teardown's waits) */
	(void)q_write(flush); (void)q_wait(M_FLUSH_DONE, 500);
	(void)q_write(stop); (void)q_wait(M_STOP_DONE, 500);
	(void)q_write(rel); (void)q_wait(M_RELRES_DONE, 500);
	return q_write(end) && q_wait(HFI_MSG_SYS_SESSION_END_DONE, 1000);
}

/* *closed: the firmware confirmed the session's end (or none was opened), so another may follow */
static bool
encode_test(bool hevc, bool *closed)
{
	const char *name = hevc ? "HEVC" : "H.264";
	const struct venus_enc_cfg cfg = { ENC_W, ENC_H, 30, 512000, 30, 1, hevc };
	uint32_t p[16], nin = 0;
	/* SYS_SET_PROPERTY, SYS_DEBUG_CONFIG {medium|high|error|fatal, to the queue} (hfi_packetization.c:268) */
	const uint32_t debug[7] = { 28, 0x10005u, 1, 1, 0x1e, 1, 0 };
	bool opened = false, ok = false;

	*closed = true;
	memset(&dc, 0, sizeof(dc));
	memset(&enc, 0, sizeof(enc));
	bfree_all();
	say("venus: encoder %s: %ux%u, %u frames\n", name, ENC_W, ENC_H, ENC_FRAMES);
	(void)q_write(debug);
	if (!enc_start(&cfg, &nin, &opened)) goto done;
	for (unsigned i = 0; i < nin; i++) {
		if ((enc.in[i] = balloc(enc.in_size)) == 0) goto done;
	}
	for (uint32_t frame = 0; frame < ENC_FRAMES; frame++) {
		uint32_t i, at;

		/* the firmware may hold inputs until it has count_min of them: wait only when none is free */
		for (;;) {
			for (i = 0; i < nin && enc.busy[i]; i++) {
			}
			if (i < nin) {
				break;
			}
			if (!q_wait(M_EBD, 1000) || dc.err != 0) {
				say("venus: encoder: no input buffer came back for frame %u\n", frame);
				enc_stall();
				goto done;
			}
		}
		at = enc.in[i];
		enc.busy[i] = true;
		enc_picture(host(at), frame);
		bflush(at, enc.in_size);
		venus_enc_etb(p, SESSION_ID, frame * 33333u, frame == ENC_FRAMES - 1 ? F_EOF | F_EOS : F_EOF, enc.in_size, at);
		if (frame < 3) {
			slow("an input picture");
		}
		if (!enc_send(p, "input frame", 0)) goto done;
	}
	while (enc.done < ENC_FRAMES && !enc.eos) {
		if (!q_wait(M_FBD, 1000)) {
			enc_stall();
			break;
		}
	}
	say("venus: encoder %s: %u frames, %u bytes (%u said), stream crc32 %08x\n", name, enc.done, enc.total, enc.dumped,
	    enc.crc);
	ok = enc.done == ENC_FRAMES && enc.total != 0 && dc.err == 0;
done:
	stop_on_session_error = false;
	if (opened) {
		*closed = enc_end();
	}
	on_packet = NULL;
	bfree_all();
	return ok;
}


/* ---- step 7: the service (iokit/Kernel/BoardVideo.cpp: HakiosVideo, for VideoToolbox's decoder) ---- */

/*
 * One decoder session at a time, for one client; the callers (BoardVideo.cpp) hold one lock around every call. The core
 * is kept running from the boot on, or with venus_auto=1 (svc_auto) brought up by the first open and down by the idle
 * timer. All of that state (core_on, the timer's deadline, the session's start and end) is under svc_lock: an open
 * and the timer never run at once, and the timer never takes the core down under a session (dc.service) nor the power
 * off under a firmware that may run (core_down: fw_stop first, the power only if TrustZone has let the image go).
 * Nothing polls while no one asks: messages are read in the callers' calls.
 */
static LCK_GRP_DECLARE(svc_grp, "hakios-venus");
static LCK_MTX_DECLARE(svc_lock, &svc_grp);
static bool svc_up;
static bool svc_auto;           /* venus_auto=1 */
static bool core_on;            /* the firmware runs and the HFI answered (kept up from the boot unless svc_auto) */
static uint32_t idle_s = 10;    /* venus_idle */
static uint32_t bringups_failed;
static uint64_t idle_deadline;  /* mach absolute time the core goes down at when no session by then; 0: not armed */
static thread_call_t idle_call;
#define BRINGUPS_MAX            3       /* in a row: then the core stays off until the next boot */
static struct { uint64_t decode_abs, frame_abs; uint32_t decodes, frames, empty, input_waits; } st;    /* a session's */

/* the power, the firmware and the HFI up: step 2, 3 and 4 as one; on failure everything the failure left is given back */
static bool
core_up(void)
{
	uint64_t t0 = mach_absolute_time(), ns;
	bool ok = false;

	if (power_on()) {
		if (fw_start() && hfi_start()) {
			ok = true;
		} else {
			fw_stop();
			if (!fw_running) {
				power_off();
			} else {
				svc_dead = true;        /* (TrustZone may still hold the image: never loaded over, never powered off) */
			}
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	say("venus: the core %s in %llu ms\n", ok ? "is up" : "did not come up", ns / 1000000);
	core_on = ok;
	return ok;
}

/* the firmware let go and the power off; a core the firmware may still run on (a clock off) is left as it is */
static void
core_down(void)
{
	fw_stop();
	if (!fw_running) {
		power_off();
		core_on = false;
		svc_dead = false;       /* (a core that had stopped answering is gone: the next open starts a fresh one) */
		say("venus: the core is down\n");
	} else {
		svc_dead = true;
	}
}

/* thread call: no session for venus_idle seconds, the core goes down (re-armed when a deadline has not come yet) */
static void
idle_fire(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	lck_mtx_lock(&svc_lock);
	if (idle_deadline != 0 && !dc.service && core_on) {
		if (mach_absolute_time() < idle_deadline) {
			thread_call_enter_delayed(idle_call, idle_deadline);
		} else {
			idle_deadline = 0;
			say("venus: no session for %u s: ", idle_s);
			core_down();
		}
	}
	lck_mtx_unlock(&svc_lock);
}

/* (with svc_lock held, no session) the core goes down venus_idle seconds from now unless a session opens first */
static void
idle_arm(void)
{
	uint64_t interval;

	if (svc_auto && core_on) {
		clock_interval_to_absolutetime_interval(idle_s, NSEC_PER_SEC, &interval);
		idle_deadline = mach_absolute_time() + interval;
		thread_call_enter_delayed(idle_call, idle_deadline);
	}
}

/* (with svc_lock held) no session there and the core up (with venus_auto brought up): 0, else why not */
static int
session_admit(void)
{
	if (!svc_up || (svc_dead && !svc_auto) || bringups_failed >= BRINGUPS_MAX) {
		return ENODEV;
	}
	if (dc.started || dc.service) {
		return EBUSY;
	}
	if (svc_auto) {
		idle_deadline = 0;
		(void)thread_call_cancel(idle_call);
		if (svc_dead && core_on) {      /* (a core that stopped answering: the firmware let go, then started again) */
			core_down();    /* (svc_dead stays set when it could not: the firmware may run, left alone) */
		}
		if (!svc_dead && !core_on) {
			if (!core_up()) {
				bringups_failed++;
				return EIO;
			}
			bringups_failed = 0;
		}
		if (svc_dead) {
			return ENODEV;
		}
	}
	return 0;
}

static int
open_locked(uint32_t width, uint32_t height, int zc, uint32_t codec)
{
	int error;

	if (codec != HFI_CODEC_H264 && codec != HFI_CODEC_HEVC) {
		return ENOTSUP;
	}
	/* (either way up; the chroma is half the size each way, so an odd size has no frame) */
	if (width < 32 || height < 32 || width > 4096 || height > 4096 || width * height > 4096 * 2304 || ((width | height) & 1) != 0) {
		return EINVAL;
	}
	if ((error = session_admit()) != 0) {
		return error;
	}
	if (codec == HFI_CODEC_HEVC && codec_dec_mask != 0 && !(codec_dec_mask & HFI_CODEC_HEVC)) {
		say("venus: the firmware has no HEVC decoder (decode mask %#x)\n", codec_dec_mask);
		idle_arm();
		return ENOTSUP;
	}
	bfree_all();
	memset(&dc, 0, sizeof(dc));
	dc.w = width;
	dc.h = height;
	dc.codec = codec;
	dc.want = 1 << 30;
	dc.service = true;
	dc.zc = zc != 0;
	nv12_layout();
	if (!dec_start()) {
		say("venus: a %ux%u %s session did not start\n", width, height, codec == HFI_CODEC_HEVC ? "HEVC" : "H.264");
		dec_close();
		bfree_all();
		memset(&dc, 0, sizeof(dc));
		idle_arm();
		return EIO;
	}
	say("venus: a %ux%u %s session for VideoToolbox%s, %u KiB of buffers\n", width, height,
	    codec == HFI_CODEC_HEVC ? "HEVC" : "H.264", dc.zc ? " (zero copy)" : "", (unsigned)((iova_next - BUF_IOVA) >> 10));
	memset(&st, 0, sizeof(st));
	return 0;
}

/* a decoder session of `codec' (an HFI_CODEC_: H.264 or HEVC) for `width' x `height'; the core brought up first with venus_auto */
int hakios_venus_open(uint32_t width, uint32_t height, int zc, uint32_t codec);
int
hakios_venus_open(uint32_t width, uint32_t height, int zc, uint32_t codec)
{
	int r;

	lck_mtx_lock(&svc_lock);
	r = open_locked(width, height, zc, codec);
	lck_mtx_unlock(&svc_lock);
	return r;
}

/* (with svc_lock held) the encoder's session ended, all of it given back */
static void
enc_close(void)
{
	if (!enc_end()) {
		svc_dead = true;        /* (it may still hold the session and its buffers: a fresh core before the next one) */
	}
	on_packet = NULL;
	(void)hakios_sm7150_smmu_space_set(space, LENT_IOVA, ~0ull, (uint32_t)round_page(enc.in_size));
	hakios_sm7150_smmu_space_sync(space);
	bfree_all();
	memset(&dc, 0, sizeof(dc));
	memset(&enc, 0, sizeof(enc));
	idle_arm();
}

/* an encoder session (for VideoToolbox's encoder of ours, components/video/video_encoder.c); *out_size: the most one frame's stream takes */
int hakios_venus_enc_open(const struct venus_enc_cfg *cfg, uint32_t *out_size);
int
hakios_venus_enc_open(const struct venus_enc_cfg *cfg, uint32_t *out_size)
{
	uint32_t nin = 0;
	bool opened = false;
	int error;

	if (!venus_enc_cfg_ok(cfg)) {
		return EINVAL;
	}
	lck_mtx_lock(&svc_lock);
	if ((error = session_admit()) != 0) {
		lck_mtx_unlock(&svc_lock);
		return error;
	}
	if (codec_enc_mask != 0 && !(codec_enc_mask & (cfg->hevc ? HFI_CODEC_HEVC : HFI_CODEC_H264))) {
		idle_arm();
		lck_mtx_unlock(&svc_lock);
		return ENOTSUP;
	}
	bfree_all();
	memset(&dc, 0, sizeof(dc));
	memset(&enc, 0, sizeof(enc));
	dc.service = true;      /* (not dc.started: every decoder call is refused) */
	dc.zc = true;           /* (the buffers below LENT_IOVA) */
	enc.service = true;
	enc.cfg = *cfg;
	enc.level = venus_enc_level(cfg);
	if (!enc_start(cfg, &nin, &opened) || dc.err != 0 || (dc.tail_iova = balloc(TAIL_BYTES)) == 0) {
		say("venus: a %ux%u %s encoder session did not start\n", cfg->w, cfg->h, cfg->hevc ? "HEVC" : "H.264");
		if (opened) {
			enc_close();
		} else {
			on_packet = NULL;
			stop_on_session_error = false;
			svc_dead = pkt[1] != HFI_MSG_SYS_SESSION_INIT_DONE && dc.err == 0;      /* (a refusal is an answer: the firmware is well) */
			bfree_all();
			memset(&dc, 0, sizeof(dc));
			memset(&enc, 0, sizeof(enc));
			idle_arm();
		}
		lck_mtx_unlock(&svc_lock);
		return EIO;
	}
	*out_size = enc.out_size;
	say("venus: a %ux%u %s encoder session for VideoToolbox, %u frames/s, %u bit/s, an IDR every %u, profile %u, level %#x\n",
	    cfg->w, cfg->h, cfg->hevc ? "HEVC" : "H.264", cfg->fps, cfg->bitrate, cfg->gop, cfg->profile, venus_enc_level(cfg));
	lck_mtx_unlock(&svc_lock);
	return 0;
}

/* the running session's bitrate and frame rate changed */
int hakios_venus_enc_rate(uint32_t bitrate, uint32_t fps);
int
hakios_venus_enc_rate(uint32_t bitrate, uint32_t fps)
{
	struct venus_enc_cfg c = enc.cfg;
	const uint32_t rate[2] = { bitrate, 0xffu }, frames[2] = { 2, fps << 16 };

	if (!dc.service || !enc.service) {
		return ENXIO;
	}
	c.bitrate = bitrate;
	c.fps = fps;
	if (!venus_enc_cfg_ok(&c)) {
		return EINVAL;
	}
	if (venus_enc_level(&c) > enc.level) {
		return ENOTSUP;         /* (the stream has said its level: a new session's) */
	}
	if ((fps != enc.cfg.fps && !enc_property("frame rate", 0x2001u, frames, 2)) ||
	    (bitrate != enc.cfg.bitrate && !enc_property("bitrate", 0x2006001u, rate, 2))) {
		return EIO;
	}
	enc.cfg = c;
	return 0;
}

/* a picture to encode: its two planes in the kernel's view of a surface, `bytes' of it from `y' on */
struct hakios_venus_src {
	uint8_t *y, *c;
	uint64_t bytes;
	uint32_t y_stride, c_stride;
};

/*
 * One picture encoded, waited for: its stream (Annex B, SPS and PPS before an IDR's) copied to the caller's `out' (user
 * space, `room' bytes), *len bytes: 0 when the rate control dropped the picture. The surface is read in place where it is
 * laid out as the core reads it, else copied. key: an IDR.
 */
int hakios_venus_encode(const struct hakios_venus_src *src, int key, uint64_t out, uint32_t room, uint32_t *len);
int
hakios_venus_encode(const struct hakios_venus_src *src, int key, uint64_t out, uint32_t room, uint32_t *len)
{
	const uint32_t stride = align_up(enc.cfg.w, 128), scan = align_up(enc.cfg.h, 32), need = stride * scan * 3 / 2;
	const uint32_t slot = (uint32_t)round_page(enc.in_size);
	uint64_t t0 = mach_absolute_time();
	uint32_t p[16], at, i;
	bool lent, done = false;
	int error = 0;

	*len = 0;
	if (!dc.service || !enc.service) {
		return ENXIO;
	}
	if (svc_dead || dc.err != 0) {
		return EIO;
	}
	lent = ((uintptr_t)src->y & (SMMU_PG - 1)) == 0 && src->y_stride == stride && src->c_stride == stride &&
	    src->c == src->y + (size_t)stride * scan && src->bytes >= need;
	if (lent) {
		uint32_t mapped = (uint32_t)MIN(src->bytes & ~(uint64_t)(SMMU_PG - 1), (uint64_t)slot);

		lent = mapped >= need && slot - mapped <= TAIL_BYTES && lent_map(LENT_IOVA, (uint64_t)(uintptr_t)src->y, mapped);
		if (lent) {
			tail_map(LENT_IOVA, mapped, slot);
		}
	}
	if (lent) {
		hakios_sm7150_smmu_space_sync(space);
		flush_dcache64((uint64_t)(uintptr_t)src->y, need, 0);
		i = ENC_LENT;
		enc.in[i] = LENT_IOVA;
	} else {
		uint8_t *to;

		i = 0;
		if (enc.in[0] == 0 && (enc.in[0] = balloc(enc.in_size)) == 0) {
			return ENOMEM;
		}
		to = host(enc.in[0]);
		for (uint32_t r = 0; r < enc.cfg.h; r++) {
			memcpy(to + (size_t)r * stride, src->y + (size_t)r * src->y_stride, enc.cfg.w);
		}
		for (uint32_t r = 0; r < enc.cfg.h / 2; r++) {
			memcpy(to + (size_t)(scan + r) * stride, src->c + (size_t)r * src->c_stride, enc.cfg.w);
		}
		bflush(enc.in[0], need);
		enc.copied++;
	}
	at = enc.in[i];
	enc.busy[i] = true;
	venus_enc_etb(p, SESSION_ID, enc.ts, F_EOF, enc.in_size, at);
	enc.ts += 1000000u / enc.cfg.fps;
	if ((key && !enc_property("a key frame", 0x2006004u, NULL, 0)) || !q_write(p)) {
		error = EIO;
	}
	/* low latency, no B frames: the picture's stream comes before another picture is given */
	for (const uint64_t until = ms_from_now(1000); error == 0 && !(done && !enc.busy[i]);) {
		if (!q_wait(0, 0) || dc.err != 0) {
			error = EIO;
			break;
		}
		for (unsigned g = 0; g < enc.ngot && error == 0; g++) {
			const struct venus_enc_fbd *f = &enc.got[g];

			if (f->offset > enc.out_size || f->filled > enc.out_size - f->offset) {
				error = EIO;
			} else if (f->filled > room - *len) {
				error = E2BIG;
			} else if (f->filled != 0) {
				bflush(f->iova, enc.out_size);
				if (copyout(host(f->iova) + f->offset, (user_addr_t)(out + *len), f->filled) != 0) {
					error = EFAULT;
				}
				*len += f->filled;
			}
			done |= !(f->flags & 0x80u);    /* (HFI_BUFFERFLAG_CODECCONFIG: parameter sets alone are no frame) */
			if (!enc_ftb(f->iova)) {
				error = EIO;
			}
		}
		enc.ngot = 0;
		if (error == 0 && !(done && !enc.busy[i])) {
			if (mach_absolute_time() >= until) {
				say("venus: encoder: no stream for a picture\n");
				enc_stall();
				error = EIO;
			} else {
				answer_wait(until);
			}
		}
	}
	if (error != 0) {
		dc.err = dc.err != 0 ? dc.err : (uint32_t)error;       /* (what was sent is not known: no more pictures in this session) */
	}
	if (lent) {
		hakios_sm7150_smmu_space_set(space, LENT_IOVA, ~0ull, slot);
		hakios_sm7150_smmu_space_sync(space);
		enc.in[i] = 0;
	}
	enc.frames++;
	enc.bytes += *len;
	enc.abs += mach_absolute_time() - t0;
	return error;
}

void hakios_venus_close(void);
void
hakios_venus_close(void)
{
	uint64_t ns_d, ns_f;

	lck_mtx_lock(&svc_lock);
	if (!dc.service) {
		lck_mtx_unlock(&svc_lock);
		return;
	}
	if (enc.service) {
		absolutetime_to_nanoseconds(enc.abs, &ns_f);
		say("venus: the encoder session: %llu frames, %llu bytes in %llu ms, %llu pictures copied; %llu interrupts since boot, %u missed\n", enc.frames, enc.bytes,
		    ns_f / 1000000, enc.copied, irq_count, irq_missed);
		enc_close();
		lck_mtx_unlock(&svc_lock);
		return;
	}
	absolutetime_to_nanoseconds(st.decode_abs, &ns_d);
	absolutetime_to_nanoseconds(st.frame_abs, &ns_f);
	say("venus: the session: %u decodes in %llu ms (%u waited for an input buffer), %u frames taken in %llu ms, "
	    "%u asks found none; %llu interrupts since boot, %u missed\n", st.decodes, ns_d / 1000000, st.input_waits, st.frames, ns_f / 1000000, st.empty,
	    irq_count, irq_missed);
	dec_close();
	while (dc.zc && dc.nopb > 0) {  /* (after the core stopped: unshown before the client lets them go) */
		lent_drop(dc.nopb - 1, false);
	}
	hakios_sm7150_smmu_space_sync(space);
	bfree_all();
	memset(&dc, 0, sizeof(dc));
	idle_arm();
	lck_mtx_unlock(&svc_lock);
}

/* the messages there are read; a reconfiguration the stream asked for done; false when the session cannot go on */
static bool
svc_pump(uint32_t ms)
{
	if (!q_wait(0, ms)) {
		svc_dead = true;
		return false;
	}
	if (dc.reconfig != 0 && !reconfig()) {
		return false;
	}
	return dc.err == 0;
}

/* `len' bytes of the caller's (user space) at `data', one access unit in Annex B; eos: the empty end-of-stream buffer */
int hakios_venus_decode(uint64_t data, uint32_t len, uint64_t tag, int eos);
int
hakios_venus_decode(uint64_t data, uint32_t len, uint64_t tag, int eos)
{
	struct vb *b = NULL;
	uint64_t t0 = mach_absolute_time();
	int r;

	if (!dc.service || !dc.started) {
		return ENXIO;
	}
	for (uint64_t until = 0; b == NULL;) {
		if (!svc_pump(0)) {
			return EIO;
		}
		for (int i = 0; i < dc.nin && b == NULL; i++) {
			if (!dc.in[i].fw) {
				b = &dc.in[i];
			}
		}
		if (b == NULL) {
			if (until == 0) {
				until = ms_from_now(200);
				st.input_waits++;
			}
			if (mach_absolute_time() >= until) {
				return EAGAIN;
			}
			answer_wait(until);
		}
	}
	if (!eos && (len == 0 || len > b->size || copyin((user_addr_t)data, host(b->iova), len) != 0)) {
		return len > b->size ? E2BIG : EFAULT;
	}
	r = etb_tagged(b, eos ? 0 : len, tag, eos != 0) ? 0 : EIO;
	st.decodes++;
	st.decode_abs += mach_absolute_time() - t0;
	return r;
}

/* where a frame goes: its two planes in the kernel's view of a surface (BoardVideo.cpp) */
struct hakios_venus_dst {
	uint8_t *y, *c;
	uint32_t y_stride, c_stride, y_rows, c_rows;
};

/*
 * The oldest decoded frame copied into `dst' (rows of the frame's width; its rows, then half as many of chroma), its tag
 * and flags returned, its buffer given back to the core. Waits up to `ms'. EAGAIN: none yet; ENOENT: the end of the
 * stream and none left.
 */
int hakios_venus_frame(uint32_t ms, const struct hakios_venus_dst *dst, uint64_t *tag, uint32_t *flags, uint32_t *size);
int
hakios_venus_frame(uint32_t ms, const struct hakios_venus_dst *dst, uint64_t *tag, uint32_t *flags, uint32_t *size)
{
	struct vb *b;
	const uint8_t *src;
	uint32_t iova, w, h;

	uint64_t t0 = mach_absolute_time();

	if (!dc.service || !dc.started || dc.zc) {
		return ENXIO;
	}
	for (const uint64_t until = ms_from_now(ms); dc.nready == 0;) {
		if (!svc_pump(0)) {
			return EIO;
		}
		if (dc.nready != 0) {
			break;
		}
		if (dc.eos || mach_absolute_time() >= until) {
			st.empty++;
			st.frame_abs += mach_absolute_time() - t0;
			return dc.eos ? ENOENT : EAGAIN;
		}
		answer_wait(until);
	}
	iova = dc.ready[0].iova;
	*tag = dc.ready[0].tag;
	*flags = dc.ready[0].flags;
	dc.nready--;
	memmove(&dc.ready[0], &dc.ready[1], sizeof(dc.ready[0]) * (unsigned)dc.nready);
	*size = (dc.w << 16) | dc.h;
	b = find_vb(dc.opb, dc.nopb, iova);
	/* (only from an output of the present layout, big enough for it: never read past a buffer) */
	src = b != NULL && b->size >= dc.ystride * dc.yscan * 3 / 2 ? host(iova) : NULL;
	if (src != NULL) {
		bflush(iova, dc.ystride * dc.yscan * 3 / 2);
	}
	w = dc.w;
	h = dc.h;
	if (src != NULL && dst != NULL && dst->y != NULL && dst->c != NULL) {
		for (uint32_t r = 0; r < h && r < dst->y_rows; r++) {
			memcpy(dst->y + (size_t)r * dst->y_stride, src + (size_t)r * dc.ystride, MIN(w, dst->y_stride));
		}
		for (uint32_t r = 0; r < h / 2 && r < dst->c_rows; r++) {
			memcpy(dst->c + (size_t)r * dst->c_stride, src + (size_t)dc.ystride * dc.yscan + (size_t)r * dc.ystride,
			    MIN(w, dst->c_stride));
		}
	}
	if (b != NULL) {
		b->fw = false;
		if (!dc.eos) {
			ftb(1, b);
		}
	}
	st.frames++;
	st.frame_abs += mach_absolute_time() - t0;
	return 0;
}

/*
 * zc: the oldest decoded frame's surface (its id), its tag and flags; the surface no longer the core's. A surface given
 * back unwritten (filled 0: the session was reconfigured) comes first. Waits up to `ms'. EAGAIN: none yet; ENOENT: the
 * end of the stream and none left.
 */
int hakios_venus_take(uint32_t ms, uint32_t *sid, uint64_t *tag, uint32_t *flags, uint32_t *size, int *filled);
int
hakios_venus_take(uint32_t ms, uint32_t *sid, uint64_t *tag, uint32_t *flags, uint32_t *size, int *filled)
{
	uint64_t t0 = mach_absolute_time();
	uint32_t iova;
	int i;

	if (!dc.service || !dc.started || !dc.zc) {
		return ENXIO;
	}
	for (const uint64_t until = ms_from_now(ms); dc.nready == 0 && dc.nempty == 0;) {
		if (!svc_pump(0)) {
			return EIO;
		}
		if (dc.nready != 0 || dc.nempty != 0) {
			break;
		}
		if (dc.eos || mach_absolute_time() >= until) {
			st.empty++;
			st.frame_abs += mach_absolute_time() - t0;
			return dc.eos ? ENOENT : EAGAIN;
		}
		answer_wait(until);
	}
	*size = (dc.w << 16) | dc.h;
	if (dc.nempty != 0) {
		*sid = dc.empty[--dc.nempty];
		*tag = 0;
		*flags = 0;
		*filled = 0;
		return 0;
	}
	iova = dc.ready[0].iova;
	*tag = dc.ready[0].tag;
	*flags = dc.ready[0].flags;
	dc.nready--;
	memmove(&dc.ready[0], &dc.ready[1], sizeof(dc.ready[0]) * (unsigned)dc.nready);
	for (i = 0; i < dc.nopb && dc.opb[i].iova != iova; i++) {
	}
	if (i == dc.nopb) {
		return EIO;
	}
	/* (what the core wrote, read past the cache's stale lines) */
	flush_dcache64(dc.lent_va[i], dc.ystride * dc.yscan * 3 / 2, 0);
	*sid = dc.lent_sid[i];
	*filled = 1;
	lent_drop(i, false);
	hakios_sm7150_smmu_space_sync(space);
	st.frames++;
	st.frame_abs += mach_absolute_time() - t0;
	return 0;
}

extern void HakiosVideoStart(void);    /* iokit/Kernel/BoardVideo.cpp */

/* ---- the run ---- */

/* venus=N; without it 7, the service for VideoToolbox, on davinci, and nothing elsewhere */
static uint32_t
venus_steps(void)
{
	uint32_t steps = strcmp(hakios_board()->name, "davinci") == 0 ? 7 : 0;

	(void)PE_parse_boot_argn("venus", &steps, sizeof(steps));
	return steps;
}

static void
venus_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t steps = venus_steps(), wait_s = 60;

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
	if (steps == 7) {
		uint32_t autostart = strcmp(hakios_board()->name, "davinci") == 0;

		/* venus_idle=N: with venus_auto=1, the seconds the core stays up after the last session closed (default 10, 1 to 3600) */
		(void)PE_parse_boot_argn("venus_auto", &autostart, sizeof(autostart));
		(void)PE_parse_boot_argn("venus_idle", &idle_s, sizeof(idle_s));
		if (autostart == 1 && idle_s != 0 && idle_s <= 3600) {
			idle_call = thread_call_allocate(idle_fire, NULL);
			svc_auto = idle_call != NULL;
		} else if (autostart == 1) {
			say("venus: venus_idle=%u is not 1 to 3600: venus_auto=1 ignored, the core stays running\n", idle_s);
		}
		if (svc_auto) {     /* the core stays off: published as it is, started by the first open */
			svc_up = true;
			HakiosVideoStart();
			say("venus: step 7: the service is up (HakiosVideo), venus_auto=1: the core starts at the first open and "
			    "stops %u s after the last session\n", idle_s);
			thread_terminate(current_thread());
			return;
		}
	}
	if (steps >= 2 && power_on()) {
		if (steps >= 3) {
			bool started = fw_start();

			core_status("after the start");
			if (started && steps >= 4) {
				bool up = hfi_start();

				core_status("after the HFI start");
				say("venus: step 4 %s\n", up ? "done: SYS_INIT answered" : "FAILED");
				if (up && steps == 7) {
					core_on = true;
					svc_up = true;
					HakiosVideoStart();
					say("venus: step 7: the service is up (HakiosVideo); the core stays running\n");
					thread_terminate(current_thread());
					return;
				}
				if (up && steps >= 5) {
					say("venus: step 5 %s\n", session_test() ? "done: an H.264 decoder session opened and closed" :
					    "FAILED");
				}
				if (up && steps >= 6) {
					say("venus: step 6 %s\n", decode_test() ? "done: the clip decoded" : "FAILED");
				}
				if (up && steps >= 8) {
					bool closed, encoded = encode_test(false, &closed);

					say("venus: step 8 %s: H.264 encoder test\n", encoded ? "done" : "FAILED");
					if (closed) {
						encoded = encode_test(true, &closed);
						say("venus: step 8 %s: HEVC encoder test\n", encoded ? "done" : "FAILED");
					}
				}
			}
			fw_stop();
			say("venus: step 3 %s\n", started ? "done: the firmware started and was shut down" : "FAILED");
		}
		if (!fw_running) {
			power_off();
			say("venus: step 2 done: powered on and off\n");
		}
	}
	say("venus: done\n");
	thread_terminate(current_thread());
}

static thread_call_t venus_call;

static void
venus_go(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990)) {
		return;         /* the SM7150 boards with the modem Wi-Fi feature only: the Pixel 4a and davinci */
	}
	if (venus_steps() != 0 &&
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
