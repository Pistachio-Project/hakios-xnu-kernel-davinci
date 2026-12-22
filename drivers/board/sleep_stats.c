/*
 * Boot-arg sleep_stats=1 (the default; 0: nothing read, nothing said): the SoC's own sleep statistics, read and
 * logged -- never written. With the screen dark the phone draws about 1.5 W where a phone that sleeps draws tens of
 * mW; these counters say whether the SoC ever reaches its deep states and which processor holds it back.
 *
 *   sleepstats: aosd N (+d) ms T (+t) | cxsd ... | apss ... mpss ... adsp ... cdsp ... slpi ...
 *
 * every 5 s while the screen is dark (hakios_screen_dark, backlight.c), and once when it goes dark and once when it
 * comes back: the counts and the milliseconds slept so far, and in brackets what they grew by since the line before.
 * One line at boot says where each block was read and which versions were found, so that a wrong layout is plain.
 *
 *  - aosd / cxsd (and a third record, normally "ddr"): the always-on processor's (AOP) record of the SoC's deep
 *    states, aosd = AOSS sleep (the crystal oscillator is shut down), cxsd = CX collapse. In the AOP's message RAM,
 *    0x0c300000; the offset of the records in it is the word at 0x0c3f0004. A record is 32 bytes: u32 type (four
 *    letters), u32 count, u64 last entered, u64 last exited, u64 accumulated (ticks of the 19.2 MHz counter).
 *    Source: vendor drivers/soc/qcom/rpm_stats.c with qcom,rpm-stats@c300000 of sdmmagpie-pm.dtsi:159-164 (reg 0xc300000 0x1000,
 *    0xc3f0004 4, qcom,num-records = <3>); Linux drivers/soc/qcom/qcom_stats.c has the same record.
 *  - mpss adsp cdsp slpi: the other processors' own records, in shared memory (SMEM, board/smem.h): items 605 (modem,
 *    host 1), 606 (audio DSP, host 2), 607 (compute DSP, host 5), 608 (sensors, host 3), found in the partition of
 *    that processor and ours, or the global one. A record is 32 bytes: u32 version, u32 count, u64 last entered,
 *    u64 last exited, u64 accumulated (counter ticks). Source: vendor rpmh_master_stat.c (master_smem_id,
 *    struct msm_rpmh_master_stats). Entered later than exited: asleep now, marked "Z".
 *  - apss: our own processors' record, which no firmware keeps: the sequencer profile unit at 0x0b221200 (vendor
 *    qcom,rpmh-master-stats@b221200, 0x60 bytes): five-word units 0x14 apart (valid, low, high), unit 2 the time CX was
 *    last powered down, unit 3 the time the cores last woke. Printed as the milliseconds of the counter ("ent",
 *    "ext"; "-" if the unit says not valid: a cx-off sequence never ran, which is what a phone that never sleeps
 *    shows), and in brackets how often they changed.
 *
 * Boot-arg sleep_report=1 (default off; needs sleep_stats=1): what keeps the SoC awake. Said once when the screen
 * has been dark for 60 s, and then every 5 minutes, after that tick's sleepstats line:
 *
 *   sleepreport: gcc votes 0x52004=... 0x5200c=... 0x7100c=... 0x4452c=... 0x502c=...
 *   sleepreport: gcc running (+v: voted): gcc_ce1_clk+v gcc_qupv3_wrap0_s0_clk+v ...
 *   sleepreport: pdc armed (enable ...): 0 rpmh_wake; 1 ee0_apps_hlos_spmi_periph_irq; ...
 *   sleepreport: rpmh tcs2 sleep en 0x...: NAME=data ...   (TCS 2-4 sleep sets, 5-7 wake sets; names from cmd-db)
 *
 * GCC: the vote words and branches are the vendor's (gcc-sdmmagpie.c, the table below), a branch runs when CBCR
 * bit 31 is clear (clk-branch.c:55). PDC keeps no pending bit (irqchip/qcom/pdc.c has only the enable banks), so the
 * pins it says are the armed ones; a pending wake source needs the GIC and is not read here. Reads only: no write to
 * the AOP, RPMh, GCC, PDC, SMEM or a PMIC's register. Everything is mapped as the other drivers map
 * theirs (ml_io_map: device memory; SMEM as in mpss.c, uncached memory). A block whose place is not known, or
 * whose contents are not what the layout says, is said as "unknown", not guessed at.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "smem.h"
#include "time.h"

#define SS_AOP_BASE             0x0c300000u     /* qcom,rpm-stats@c300000: the AOP's message RAM */
#define SS_AOP_OFFSET_WORD      0x0c3f0004u     /* ... and the word in it that says where the records are */
#define SS_AOP_RECORDS          3u
#define SS_AOP_RECORD_SIZE      32u
#define SS_AOP_MAX_OFFSET       0x000fff00u     /* (inside the message RAM's 1 MiB; on davinci the word reads 0xf0048: the records sit in the offset word's own page) */
#define SS_APSS_UNITS           0x0b221200u     /* qcom,rpmh-master-stats@b221200 */
#define SS_APSS_UNIT_DIST       0x14u
#define SS_APSS_SIZE            0x60u
#define SS_SMEM_DEFAULT         0x86000000u     /* SM7150: smem_region, reserved-memory smem@86000000 */
#define SS_SMEM_DEFAULT_SIZE    0x00200000u
#define SS_TICKS_PER_MS         19200u          /* the always-on counter: 19.2 MHz */
#define SS_PERIOD_MS            5000u
#define SS_HOST_APPS            0
#define SS_GCC_MAP              0x90000u        /* the clock controller's registers: the branches reach 0x8c010 (reg 0x100000 0x1f0000, sdmmagpie.dtsi:917) */
#define SS_GCC_CBCR_OFF         (1u << 31)      /* a branch's CBCR: set while its clock is off (clk-branch.c:55) */
#define SS_GCC_WORDS            6u
#define SS_PDC_PA               0x0b220000u     /* the system PDC: reg 0xb220000 0x400 (sdmmagpie.dtsi:787-789) */
#define SS_PDC_SIZE             0x400u
#define SS_PDC_ENABLE_BANK      0x10u           /* irqchip/qcom/pdc.c:39: enable bit pin % 32 of bank pin / 32, 4 bytes each */
#define SS_PDC_PINS             126u            /* pdc-sdmmagpie.c: pins 0-125 (the table below) */
#define SS_PDC_BANKS            4u
#define SS_REPORT_FIRST_US      (60ull * 1000000ull)
#define SS_REPORT_EVERY_US      (300ull * 1000000ull)

struct ss_record {
	bool     ok;
	char     name[5];
	uint32_t version, count;
	uint64_t entered, exited, acc;
};

#define SS_MASTERS      4u
static const struct {
	const char *name;
	uint16_t host;
	uint32_t item;
} ss_master[SS_MASTERS] = {
	{ "mpss", 1, 605 }, { "adsp", 2, 606 }, { "cdsp", 5, 607 }, { "slpi", 3, 608 },
};

struct ss_snapshot {
	struct ss_record aop[SS_AOP_RECORDS];
	struct ss_record master[SS_MASTERS];
	bool apss_ok;
	uint64_t apss_ent, apss_ext;
	uint32_t apss_changes;
};

static vm_offset_t ss_aop, ss_apss;     /* mapped: the records; the profile units */
static struct hakios_smem ss_smem;
static uint32_t ss_smem_phys, ss_aop_at;
static uint32_t ss_item_at[SS_MASTERS];  /* where each master's item is in SMEM (0: not there) */
static uint32_t ss_item_size[SS_MASTERS];
static vm_offset_t ss_msgram, ss_stats_page;    /* mapped: the AOP's message RAM page, the page with the offset word */
static uint32_t ss_offset_word;
static volatile uint32_t ss_dark;
static int ss_event;
static vm_offset_t ss_gcc_regs, ss_pdc_regs;   /* mapped: the clock controller, the PDC */
static bool ss_report_on;
static uint64_t ss_report_at;

static uint64_t
ss_rd64(vm_offset_t at)
{
	uint32_t low = rd(at);

	return ((uint64_t)rd(at + 4) << 32) | low;
}

static void
ss_read_aop(struct ss_snapshot *s)
{
	for (uint32_t i = 0; i < SS_AOP_RECORDS; i++) {
		struct ss_record *r = &s->aop[i];
		vm_offset_t at = ss_aop + i * SS_AOP_RECORD_SIZE;
		uint32_t type;

		bzero(r, sizeof(*r));
		if (ss_aop == 0) {
			continue;
		}
		type = rd(at);
		memcpy(r->name, &type, 4);
		for (uint32_t c = 0; c < 4; c++) {      /* four printable letters, or this is not a record */
			if (r->name[c] < 'a' || r->name[c] > 'z') {
				r->name[c] = '?';
			}
		}
		r->count = rd(at + 4);
		r->entered = ss_rd64(at + 8);
		r->exited = ss_rd64(at + 16);
		r->acc = ss_rd64(at + 24);
		r->ok = true;
	}
}

static void
ss_read_masters(struct ss_snapshot *s)
{
	for (uint32_t i = 0; i < SS_MASTERS; i++) {
		struct ss_record *r = &s->master[i];
		uint32_t raw[8];

		bzero(r, sizeof(*r));
		if (ss_item_at[i] == 0 || !hakios_smem_peek(&ss_smem, ss_item_at[i], raw, sizeof(raw))) {
			continue;
		}
		r->version = raw[0];
		r->count = raw[1];
		r->entered = ((uint64_t)raw[3] << 32) | raw[2];
		r->exited = ((uint64_t)raw[5] << 32) | raw[4];
		r->acc = ((uint64_t)raw[7] << 32) | raw[6];
		r->ok = true;
	}
}

static void
ss_read_apss(struct ss_snapshot *s, const struct ss_snapshot *was)
{
	s->apss_ok = false;
	s->apss_ent = s->apss_ext = 0;
	s->apss_changes = was != NULL ? was->apss_changes : 0;
	if (ss_apss == 0) {
		return;
	}
	if ((rd(ss_apss + 2 * SS_APSS_UNIT_DIST) & 1) != 0 && (rd(ss_apss + 3 * SS_APSS_UNIT_DIST) & 1) != 0) {
		s->apss_ent = ss_rd64(ss_apss + 2 * SS_APSS_UNIT_DIST + 4);
		s->apss_ext = ss_rd64(ss_apss + 3 * SS_APSS_UNIT_DIST + 4);
		s->apss_ok = true;
		if (was != NULL && was->apss_ok && (was->apss_ent != s->apss_ent || was->apss_ext != s->apss_ext)) {
			s->apss_changes++;
		}
	}
}

static void
ss_read(struct ss_snapshot *s, const struct ss_snapshot *was)
{
	ss_read_aop(s);
	ss_read_masters(s);
	ss_read_apss(s, was);
}

/* time slept so far; a processor that is asleep as we look has been, since it went in, too */
static uint64_t
ss_ms(const struct ss_record *r)
{
	return r->acc / SS_TICKS_PER_MS;
}

static int
ss_one(char *buf, size_t size, const char *name, const struct ss_record *now, const struct ss_record *was)
{
	if (!now->ok) {
		return snprintf(buf, size, "%s unknown", name);
	}
	return snprintf(buf, size, "%s %u (+%u) ms %llu (+%llu)%s", name, now->count, now->count - (was->ok ? was->count : now->count),
	    ss_ms(now), ss_ms(now) - (was->ok ? ss_ms(was) : ss_ms(now)), now->entered > now->exited ? " Z" : "");
}

static void
ss_say(const char *what, const struct ss_snapshot *now, const struct ss_snapshot *was)
{
	char line[360];
	int at = snprintf(line, sizeof(line), "sleepstats: %s", what);

	for (uint32_t i = 0; i < SS_AOP_RECORDS && at < (int)sizeof(line) - 60; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, "%s", i == 0 ? " " : " | ");
		at += ss_one(line + at, sizeof(line) - (size_t)at, now->aop[i].ok ? now->aop[i].name : "aop", &now->aop[i], &was->aop[i]);
	}
	if (now->apss_ok) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " | apss ent %llu ext %llu (+%u)", now->apss_ent / SS_TICKS_PER_MS,
		    now->apss_ext / SS_TICKS_PER_MS, now->apss_changes - was->apss_changes);
	} else {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " | apss ent - ext - (+0)");
	}
	for (uint32_t i = 0; i < SS_MASTERS && at < (int)sizeof(line) - 60; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " | ");
		at += ss_one(line + at, sizeof(line) - (size_t)at, ss_master[i].name, &now->master[i], &was->master[i]);
	}
	hakios_say("%s\n", line);
}

static void
ss_boot_line(const struct ss_snapshot *s)
{
	char line[360];
	int at = snprintf(line, sizeof(line), "sleepstats: offset word (%#x) = %#x; aop records at %#x", SS_AOP_OFFSET_WORD, ss_offset_word,
	    SS_AOP_BASE + ss_aop_at);

	if (ss_aop == 0) {
		at = snprintf(line, sizeof(line), "sleepstats: offset word (%#x) = %#x: aop records unknown (not usable)", SS_AOP_OFFSET_WORD, ss_offset_word);
	}
	for (uint32_t i = 0; i < SS_AOP_RECORDS && ss_aop != 0; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s", s->aop[i].name);
	}
	at += snprintf(line + at, sizeof(line) - (size_t)at, "; apss units %#x%s; smem %#x:", SS_APSS_UNITS, ss_apss != 0 ? "" : " unmapped",
	    ss_smem_phys);
	for (uint32_t i = 0; i < SS_MASTERS; i++) {
		if (s->master[i].ok) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s item %u v%#x at %#x (%u bytes) ent %llu ext %llu acc %llu;", ss_master[i].name,
			    ss_master[i].item, s->master[i].version, ss_smem_phys + ss_item_at[i], ss_item_size[i], s->master[i].entered,
			    s->master[i].exited, s->master[i].acc);
		} else {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s unknown;", ss_master[i].name);
		}
	}
	hakios_say("%s\n", line);
}

/* the lookups of one item, said: which partition (ours with the master, the global one) holds it, and how many items each has */
static void
ss_lookup_say(uint32_t i)
{
	uint32_t cl = 0, psize = 0, gcl = 0, gsize = 0, found, size = 0;
	uint32_t part = hakios_smem_partition(&ss_smem, SS_HOST_APPS, ss_master[i].host, &cl, &psize);
	uint32_t glob = hakios_smem_partition(&ss_smem, SMEM_GLOBAL, SMEM_GLOBAL, &gcl, &gsize);
	struct smem_item list[2];
	char present[96] = "";
	int at = 0;

	/* which of the items 600..620 each has (the master statistics' numbers lie in there) */
	for (uint32_t it = 600; it <= 620; it++) {
		bool in_p = part != 0 && hakios_smem_items_of(&ss_smem, part, cl, list, 1, it) != 0;
		bool in_g = glob != 0 && hakios_smem_items_of(&ss_smem, glob, gcl, list, 1, it) != 0;

		if ((in_p || in_g) && at < (int)sizeof(present) - 12) {
			at += snprintf(present + at, sizeof(present) - (size_t)at, " %u%s%s", it, in_p ? "p" : "", in_g ? "g" : "");
		}
	}
	found = hakios_smem_item(&ss_smem, SS_HOST_APPS, ss_master[i].host, ss_master[i].item, &size);
	hakios_say("sleepstats: lookup %s item %u host %u: private partition %s %#x (%#x bytes), global %s %#x; item %s%s; of 600-620 present:%s\n",
	    ss_master[i].name, ss_master[i].item, ss_master[i].host, part != 0 ? "at" : "none", part, psize, glob != 0 ? "at" : "none", glob,
	    found != 0 ? "at " : "not there", "", at != 0 ? present : " none");
	if (found != 0) {
		hakios_say("sleepstats: lookup %s: item at %#x, %u bytes\n", ss_master[i].name, found, size);
	}
}

static void
ss_lookup(bool say_it)
{
	for (uint32_t i = 0; i < SS_MASTERS; i++) {
		uint32_t size = 0, at;

		if (ss_item_at[i] != 0) {
			continue;
		}
		if (say_it) {
			ss_lookup_say(i);
		}
		at = hakios_smem_item(&ss_smem, SS_HOST_APPS, ss_master[i].host, ss_master[i].item, &size);
		/* (an item that is not 32 bytes is not this layout) */
		if (at != 0 && size >= 32) {
			ss_item_at[i] = at;
			ss_item_size[i] = size;
			if (!say_it) {
				hakios_say("sleepstats: %s item %u appeared at %#x, %u bytes\n", ss_master[i].name, ss_master[i].item,
				    ss_smem_phys + at, size);
			}
		}
	}
}

/* the AOP's records: the offset word is read again until it is usable (the firmware may write it late) */
static void
ss_map_aop(void)
{
	uint32_t offset;

	if (ss_aop != 0 || ss_stats_page == 0) {
		return;
	}
	offset = ss_offset_word = rd(ss_stats_page + (SS_AOP_OFFSET_WORD & 0xfffu));
	/* a word that is an address in the message RAM, not an offset into it, is taken as one */
	if (offset >= SS_AOP_BASE && offset < SS_AOP_BASE + SS_AOP_MAX_OFFSET) {
		offset -= SS_AOP_BASE;
	}
	if (offset != 0 && (offset & 3) == 0 && offset < SS_AOP_MAX_OFFSET) {
		vm_offset_t page = ml_io_map((SS_AOP_BASE + offset) & ~0xfffu, 0x2000);

		if (page != 0) {
			ss_aop = page + ((SS_AOP_BASE + offset) & 0xfffu);
			ss_aop_at = offset;
		}
	}
}

/* the first 0x40 bytes of a mapped block, as words */
static void
ss_dump(const char *what, uint32_t phys, vm_offset_t at)
{
	char line[200];
	int n = snprintf(line, sizeof(line), "sleepstats: raw %s %#x:", what, phys);

	for (uint32_t w = 0; at != 0 && w < 16; w++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", rd(at + w * 4));
	}
	hakios_say("%s\n", line);
}

static void
ss_map(void)
{
	const struct hakios_board *b = hakios_board();
	uint32_t smem_size;

	ss_stats_page = ml_io_map(SS_AOP_OFFSET_WORD & ~0xfffu, 0x1000);
	ss_msgram = ml_io_map(SS_AOP_BASE, 0x1000);
	ss_map_aop();
	ss_apss = ml_io_map(SS_APSS_UNITS & ~0xfffu, 0x1000);
	if (ss_apss != 0) {
		ss_apss += SS_APSS_UNITS & 0xfffu;
	}
	ss_smem_phys = b->ipc.smem != 0 ? b->ipc.smem : SS_SMEM_DEFAULT;
	smem_size = b->ipc.smem_size != 0 ? b->ipc.smem_size : SS_SMEM_DEFAULT_SIZE;
	ss_smem.at = (const volatile uint8_t *)ml_io_map_wcomb(ss_smem_phys, smem_size);
	ss_smem.size = ss_smem.at != NULL ? smem_size : 0;
	/* mapped only for sleep_report=1: nothing is touched without its boot-arg */
	ss_gcc_regs = ss_report_on && b->clocks.gcc != 0 ? ml_io_map(b->clocks.gcc, SS_GCC_MAP) : 0;
	ss_pdc_regs = ss_report_on ? ml_io_map(SS_PDC_PA, SS_PDC_SIZE) : 0;
	ss_lookup(true);
}

/* sleep_report=1: the GCC votes and running branches, the PDC pins armed, and the RSC's sleep and wake sets */
struct ss_gcc_branch {
	uint32_t vote;                        /* the vote word (enable_reg) */
	uint8_t bit;                          /* its bit (enable_mask) */
	uint32_t halt;                        /* the branch's CBCR (halt_reg); 0: none, only the vote shows it */
	const char *name;
};
static const uint32_t ss_gcc_word[SS_GCC_WORDS] = { 0x52000, 0x52004, 0x5200c, 0x7100c, 0x4452c, 0x502c };
/* gcc-sdmmagpie.c: every clk_branch of the file, with the vendor's names (113 rows; the first 47 vote in the words above) */
static const struct ss_gcc_branch ss_gcc[] = {
	{ 0x52004, 10, 0x38004, "gcc_boot_rom_ahb_clk" },
	{ 0x52004,  3, 0x4100c, "gcc_ce1_ahb_clk" },
	{ 0x52004,  4, 0x41008, "gcc_ce1_axi_clk" },
	{ 0x52004,  5, 0x41004, "gcc_ce1_clk" },
	{ 0x502c,  0, 0x502c, "gcc_cfg_noc_usb3_prim_axi_clk" },
	{ 0x52004, 21, 0x48000, "gcc_cpuss_ahb_clk" },
	{ 0x4452c,  0, 0x4452c, "gcc_ddrss_gpu_axi_clk" },
	{ 0x52004, 18, 0x0, "gcc_disp_gpll0_clk_src" },
	{ 0x52004, 19, 0x0, "gcc_disp_gpll0_div_clk_src" },
	{ 0x52004, 15, 0x0, "gcc_gpu_gpll0_clk_src" },
	{ 0x52004, 16, 0x0, "gcc_gpu_gpll0_div_clk_src" },
	{ 0x7100c,  0, 0x7100c, "gcc_gpu_memnoc_gfx_clk" },
	{ 0x52004, 25, 0x0, "gcc_npu_gpll0_clk_src" },
	{ 0x52004, 26, 0x0, "gcc_npu_gpll0_div_clk_src" },
	{ 0x5200c,  3, 0x6b01c, "gcc_pcie_0_aux_clk" },
	{ 0x5200c,  2, 0x6b018, "gcc_pcie_0_cfg_ahb_clk" },
	{ 0x5200c,  1, 0x6b014, "gcc_pcie_0_mstr_axi_clk" },
	{ 0x5200c,  4, 0x6b020, "gcc_pcie_0_pipe_clk" },
	{ 0x5200c,  0, 0x6b010, "gcc_pcie_0_slv_axi_clk" },
	{ 0x5200c,  5, 0x6b00c, "gcc_pcie_0_slv_q2a_axi_clk" },
	{ 0x52004, 13, 0x34004, "gcc_prng_ahb_clk" },
	{ 0x5200c,  9, 0x17014, "gcc_qupv3_wrap0_core_2x_clk" },
	{ 0x5200c,  8, 0x1700c, "gcc_qupv3_wrap0_core_clk" },
	{ 0x5200c, 10, 0x17030, "gcc_qupv3_wrap0_s0_clk" },
	{ 0x5200c, 11, 0x17160, "gcc_qupv3_wrap0_s1_clk" },
	{ 0x5200c, 12, 0x17290, "gcc_qupv3_wrap0_s2_clk" },
	{ 0x5200c, 13, 0x173c0, "gcc_qupv3_wrap0_s3_clk" },
	{ 0x5200c, 14, 0x174f0, "gcc_qupv3_wrap0_s4_clk" },
	{ 0x5200c, 15, 0x17620, "gcc_qupv3_wrap0_s5_clk" },
	{ 0x5200c, 16, 0x17750, "gcc_qupv3_wrap0_s6_clk" },
	{ 0x5200c, 17, 0x17880, "gcc_qupv3_wrap0_s7_clk" },
	{ 0x5200c, 18, 0x18004, "gcc_qupv3_wrap1_core_2x_clk" },
	{ 0x5200c, 19, 0x18008, "gcc_qupv3_wrap1_core_clk" },
	{ 0x5200c, 22, 0x18014, "gcc_qupv3_wrap1_s0_clk" },
	{ 0x5200c, 23, 0x18144, "gcc_qupv3_wrap1_s1_clk" },
	{ 0x5200c, 24, 0x18274, "gcc_qupv3_wrap1_s2_clk" },
	{ 0x5200c, 25, 0x183a4, "gcc_qupv3_wrap1_s3_clk" },
	{ 0x5200c, 26, 0x184d4, "gcc_qupv3_wrap1_s4_clk" },
	{ 0x5200c, 27, 0x18604, "gcc_qupv3_wrap1_s5_clk" },
	{ 0x5200c, 28, 0x18734, "gcc_qupv3_wrap1_s6_clk" },
	{ 0x5200c, 29, 0x18864, "gcc_qupv3_wrap1_s7_clk" },
	{ 0x5200c,  6, 0x17004, "gcc_qupv3_wrap_0_m_ahb_clk" },
	{ 0x5200c,  7, 0x17008, "gcc_qupv3_wrap_0_s_ahb_clk" },
	{ 0x5200c, 20, 0x1800c, "gcc_qupv3_wrap_1_m_ahb_clk" },
	{ 0x5200c, 21, 0x18010, "gcc_qupv3_wrap_1_s_ahb_clk" },
	{ 0x52004,  0, 0x4144, "gcc_sys_noc_cpuss_ahb_clk" },
	{ 0x52004, 22, 0x48004, "gcc_cpuss_gnoc_clk" },	{ 0x2800c, 0, 0x2800c, "gcc_aggre_noc_pcie_tbu_clk" },
	{ 0x82024, 0, 0x82024, "gcc_aggre_ufs_phy_axi_clk" },
	{ 0x82024, 1, 0x82024, "gcc_aggre_ufs_phy_axi_hw_ctl_clk" },
	{ 0x8201c, 0, 0x8201c, "gcc_aggre_usb3_prim_axi_clk" },
	{ 0x7a050, 0, 0x7a050, "gcc_apc_vs_clk" },
	{ 0xb008, 0, 0xb008, "gcc_camera_ahb_clk" },
	{ 0xb020, 0, 0xb020, "gcc_camera_hf_axi_clk" },
	{ 0xb06c, 0, 0xb06c, "gcc_camera_sf_axi_clk" },
	{ 0xb02c, 0, 0xb02c, "gcc_camera_xo_clk" },
	{ 0x48008, 0, 0x48008, "gcc_cpuss_rbcpr_clk" },
	{ 0xb00c, 0, 0xb00c, "gcc_disp_ahb_clk" },
	{ 0xb024, 0, 0xb024, "gcc_disp_hf_axi_clk" },
	{ 0xb070, 0, 0xb070, "gcc_disp_sf_axi_clk" },
	{ 0xb030, 0, 0xb030, "gcc_disp_xo_clk" },
	{ 0x64000, 0, 0x64000, "gcc_gp1_clk" },
	{ 0x65000, 0, 0x65000, "gcc_gp2_clk" },
	{ 0x66000, 0, 0x66000, "gcc_gp3_clk" },
	{ 0x71004, 0, 0x71004, "gcc_gpu_cfg_ahb_clk" },
	{ 0x71018, 0, 0x71018, "gcc_gpu_snoc_dvm_gfx_clk" },
	{ 0x7a04c, 0, 0x7a04c, "gcc_gpu_vs_clk" },
	{ 0x4d008, 0, 0x4d008, "gcc_npu_axi_clk" },
	{ 0x4d004, 0, 0x4d004, "gcc_npu_cfg_ahb_clk" },
	{ 0x8c008, 0, 0x8c008, "gcc_pcie_0_clkref_clk" },
	{ 0x6f004, 0, 0x6f004, "gcc_pcie_phy_aux_clk" },
	{ 0x6f02c, 0, 0x6f02c, "gcc_pcie_phy_refgen_clk" },
	{ 0x3300c, 0, 0x3300c, "gcc_pdm2_clk" },
	{ 0x33004, 0, 0x33004, "gcc_pdm_ahb_clk" },
	{ 0x33008, 0, 0x33008, "gcc_pdm_xo4_clk" },
	{ 0x12008, 0, 0x12008, "gcc_sdcc1_ahb_clk" },
	{ 0x1200c, 0, 0x1200c, "gcc_sdcc1_apps_clk" },
	{ 0x12040, 0, 0x12040, "gcc_sdcc1_ice_core_clk" },
	{ 0x14008, 0, 0x14008, "gcc_sdcc2_ahb_clk" },
	{ 0x14004, 0, 0x14004, "gcc_sdcc2_apps_clk" },
	{ 0x16008, 0, 0x16008, "gcc_sdcc4_ahb_clk" },
	{ 0x16004, 0, 0x16004, "gcc_sdcc4_apps_clk" },
	{ 0x36004, 0, 0x36004, "gcc_tsif_ahb_clk" },
	{ 0x3600c, 0, 0x3600c, "gcc_tsif_inactivity_timers_clk" },
	{ 0x36008, 0, 0x36008, "gcc_tsif_ref_clk" },
	{ 0x8c000, 0, 0x8c000, "gcc_ufs_mem_clkref_clk" },
	{ 0x77014, 0, 0x77014, "gcc_ufs_phy_ahb_clk" },
	{ 0x77038, 0, 0x77038, "gcc_ufs_phy_axi_clk" },
	{ 0x77038, 1, 0x77038, "gcc_ufs_phy_axi_hw_ctl_clk" },
	{ 0x77090, 0, 0x77090, "gcc_ufs_phy_ice_core_clk" },
	{ 0x77090, 1, 0x77090, "gcc_ufs_phy_ice_core_hw_ctl_clk" },
	{ 0x77094, 0, 0x77094, "gcc_ufs_phy_phy_aux_clk" },
	{ 0x77094, 1, 0x77094, "gcc_ufs_phy_phy_aux_hw_ctl_clk" },
	{ 0x7701c, 0, 0x7701c, "gcc_ufs_phy_rx_symbol_0_clk" },
	{ 0x77018, 0, 0x77018, "gcc_ufs_phy_tx_symbol_0_clk" },
	{ 0x7708c, 0, 0x7708c, "gcc_ufs_phy_unipro_core_clk" },
	{ 0x7708c, 1, 0x7708c, "gcc_ufs_phy_unipro_core_hw_ctl_clk" },
	{ 0xf010, 0, 0xf010, "gcc_usb30_prim_master_clk" },
	{ 0xf018, 0, 0xf018, "gcc_usb30_prim_mock_utmi_clk" },
	{ 0xf014, 0, 0xf014, "gcc_usb30_prim_sleep_clk" },
	{ 0x8c010, 0, 0x8c010, "gcc_usb3_prim_clkref_clk" },
	{ 0xf050, 0, 0xf050, "gcc_usb3_prim_phy_aux_clk" },
	{ 0xf054, 0, 0xf054, "gcc_usb3_prim_phy_com_aux_clk" },
	{ 0xf058, 0, 0x0, "gcc_usb3_prim_phy_pipe_clk" },
	{ 0x6a004, 0, 0x6a004, "gcc_usb_phy_cfg_ahb2phy_clk" },
	{ 0x7a00c, 0, 0x7a00c, "gcc_vdda_vs_clk" },
	{ 0x7a004, 0, 0x7a004, "gcc_vddcx_vs_clk" },
	{ 0x7a008, 0, 0x7a008, "gcc_vddmx_vs_clk" },
	{ 0xb004, 0, 0xb004, "gcc_video_ahb_clk" },
	{ 0xb01c, 0, 0xb01c, "gcc_video_axi_clk" },
	{ 0xb028, 0, 0xb028, "gcc_video_xo_clk" },
	{ 0x7a014, 0, 0x7a014, "gcc_vs_ctrl_ahb_clk" },
	{ 0x7a010, 0, 0x7a010, "gcc_vs_ctrl_clk" },
};

/* pdc-sdmmagpie.c: the name of each pin, in pin order (the vendor's comment) */
static const char *const ss_pdc_name[SS_PDC_PINS] = {
	"rpmh_wake",
	"ee0_apps_hlos_spmi_periph_irq",
	"ee1_apps_trustzone_spmi_periph_irq",
	"secure_wdog_expired",
	"secure_wdog_bark_irq",
	"aop_wdog_expired_irq",
	"qmp_usb3_lfps_rxterm_irq",
	"not-connected",
	"eud_p0_dmse_int_mx",
	"eud_p0_dpse_int_mx",
	"not-connected",
	"not-connected",
	"eud_int_mx[1]",
	"ssc_xpu_irq_summary",
	"wd_bite_apps",
	"ssc_vmidmt_irq_summary",
	"sdc_gpo[0]",
	"not-connected",
	"aoss_pmic_arb_mpu_xpu_summary_irq",
	"rpmh_wake_2",
	"apps_pdc_irq_in_20",
	"apps_pdc_irq_in_21",
	"pdc_apps_epcb_timeout_summary_irq",
	"spmi_protocol_irq",
	"tsense0_tsense_max_min_int",
	"tsense1_tsense_max_min_int",
	"tsense0_upper_lower_intr",
	"tsense1_upper_lower_intr",
	"tsense0_critical_intr",
	"tsense1_critical_intr",
	"core_bi_px_gpio_82",
	"core_bi_px_gpio_78",
	"core_bi_px_gpio_69",
	"core_bi_px_gpio_31",
	"core_bi_px_gpio_43",
	"core_bi_px_gpio_42",
	"core_bi_px_gpio_48",
	"core_bi_px_gpio_49",
	"core_bi_px_gpio_50",
	"core_bi_px_gpio_52",
	"core_bi_px_gpio_0",
	"core_bi_px_gpio_6",
	"core_bi_px_gpio_4",
	"core_bi_px_gpio_34",
	"core_bi_px_gpio_65",
	"core_bi_px_gpio_56",
	"core_bi_px_gpio_57",
	"core_bi_px_gpio_59",
	"core_bi_px_gpio_62",
	"core_bi_px_gpio_67",
	"core_bi_px_gpio_3",
	"core_bi_px_gpio_11",
	"core_bi_px_gpio_26",
	"core_bi_px_gpio_37",
	"core_bi_px_gpio_70",
	"core_bi_px_gpio_68",
	"core_bi_px_gpio_30",
	"core_bi_px_gpio_9",
	"core_bi_px_gpio_84",
	"core_bi_px_gpio_86",
	"core_bi_px_gpio_87",
	"core_bi_px_gpio_24",
	"core_bi_px_gpio_33",
	"core_bi_px_gpio_38",
	"core_bi_px_gpio_73",
	"core_bi_px_gpio_88",
	"core_bi_px_gpio_89",
	"core_bi_px_gpio_90",
	"core_bi_px_gpio_91",
	"core_bi_px_gpio_92",
	"core_bi_px_gpio_5",
	"core_bi_px_gpio_74",
	"core_bi_px_gpio_39",
	"core_bi_px_gpio_45",
	"core_bi_px_gpio_64",
	"core_bi_px_gpio_93",
	"core_bi_px_gpio_96",
	"core_bi_px_gpio_98",
	"core_bi_px_gpio_101",
	"core_bi_px_gpio_110",
	"core_bi_px_gpio_10",
	"core_bi_px_gpio_32",
	"core_bi_px_gpio_47",
	"core_bi_px_gpio_58",
	"core_bi_px_gpio_94",
	"core_bi_px_gpio_113",
	"gp_irq_hvm[56]",
	"gp_irq_hvm[57]",
	"gp_irq_hvm[58]",
	"gp_irq_hvm[59]",
	"core_bi_px_gpio_22",
	"core_bi_px_gpio_36",
	"core_bi_px_gpio_55",
	"core_bi_px_gpio_66",
	"core_bi_px_gpio_95",
	"bi_px_ssc_27_mx",
	"bi_px_ssc_28_mx",
	"bi_px_ssc_29_mx",
	"bi_px_ssc_30_mx",
	"core_bi_px_gpio_104",
	"core_bi_px_gpio_30",
	"core_bi_px_gpio_41",
	"core_bi_px_gpio_53",
	"core_bi_px_gpio_85",
	"core_bi_px_gpio_109",
	"bi_px_ssc_18_mx",
	"bi_px_ssc_20_mx",
	"bi_px_ssc_23_mx",
	"bi_px_ssc_24_mx",
	"bi_px_ssc_25_mx",
	"bi_px_ssc_26_mx",
	"core_bi_px_sdc1_data_1",
	"core_bi_px_sdc2_data[1]",
	"core_bi_px_sdc2_data[3]",
	"core_bi_px_sdc2_cmd",
	"gp_irq_hvm[85]",
	"gp_irq_hvm[86]",
	"gp_irq_hvm[87]",
	"gp_irq_hvm[88]",
	"gp_irq_hvm[89]",
	"gp_irq_hvm[90]",
	"gp_irq_hvm[91]",
	"gp_irq_hvm[92]",
	"core_bi_px_gpio_0",
	"core_bi_px_gpio_59",
	"core_bi_px_gpio_6",
};

static void
ss_gcc_say(void)
{
	char line[320];
	int at;
	size_t n;

	if (ss_gcc_regs == 0) {
		hakios_say("sleepreport: gcc unknown (no clocks { gcc } in the SoC file)\n");
		return;
	}
	at = snprintf(line, sizeof(line), "sleepreport: gcc votes");
	for (uint32_t w = 0; w < SS_GCC_WORDS; w++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x=%#x", ss_gcc_word[w], rd(ss_gcc_regs + ss_gcc_word[w]));
	}
	hakios_say("%s\n", line);
	at = snprintf(line, sizeof(line), "sleepreport: gcc running (+v: voted):");
	for (n = 0; n < sizeof(ss_gcc) / sizeof(ss_gcc[0]); n++) {
		const struct ss_gcc_branch *g = &ss_gcc[n];
		bool voted = ((rd(ss_gcc_regs + g->vote) >> g->bit) & 1) != 0;
		bool running = g->halt != 0 ? (rd(ss_gcc_regs + g->halt) & SS_GCC_CBCR_OFF) == 0 : voted;

		if (!running) {
			continue;
		}
		if (at > 240) {
			hakios_say("%s\n", line);
			at = snprintf(line, sizeof(line), "sleepreport: gcc running (cont.):");
		}
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s%s", g->name, voted ? "+v" : "");
	}
	hakios_say("%s\n", line);
}

static void
ss_pdc_say(void)
{
	char line[320];
	uint32_t bank[SS_PDC_BANKS];
	int at;

	if (ss_pdc_regs == 0) {
		hakios_say("sleepreport: pdc unknown\n");
		return;
	}
	for (uint32_t k = 0; k < SS_PDC_BANKS; k++) {
		bank[k] = rd(ss_pdc_regs + SS_PDC_ENABLE_BANK + 4 * k);
	}
	at = snprintf(line, sizeof(line), "sleepreport: pdc armed (enable %#x %#x %#x %#x):", bank[0], bank[1], bank[2], bank[3]);
	for (uint32_t p = 0; p < SS_PDC_PINS; p++) {
		if (((bank[p / 32] >> (p % 32)) & 1) == 0) {
			continue;
		}
		if (at > 240) {
			hakios_say("%s\n", line);
			at = snprintf(line, sizeof(line), "sleepreport: pdc armed (cont.):");
		}
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %u %s;", p, ss_pdc_name[p]);
	}
	hakios_say("%s\n", line);
}

void hakios_rpmh_sleep_say(void);       /* sm7150_rpmh.c */
static void
ss_report(void)
{
	ss_gcc_say();
	ss_pdc_say();
	hakios_rpmh_sleep_say();
}

static void
ss_thread(void *arg __unused, wait_result_t w __unused)
{
	static struct ss_snapshot was, now;
	bool dark = false;

	ss_map();
	ss_read(&was, NULL);
	ss_boot_line(&was);
	ss_dump("AOP msg RAM", SS_AOP_BASE, ss_msgram);
	ss_dump("offset page", SS_AOP_OFFSET_WORD & ~0xfffu, ss_stats_page);
	if (ss_aop != 0) {
		ss_dump("AOP records", SS_AOP_BASE + ss_aop_at, ss_aop);
	}
	for (;;) {
		bool tick;

		if (ss_dark) {
			assert_wait_timeout(&ss_event, THREAD_UNINT, SS_PERIOD_MS, NSEC_PER_MSEC);
		} else {
			assert_wait(&ss_event, THREAD_UNINT);   /* lit: asleep until the next change */
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
		tick = ss_dark != 0 && (bool)ss_dark == dark;
		if ((bool)ss_dark == dark && !tick) {
			continue;       /* (a wake-up that changed nothing) */
		}
		ss_map_aop();
		ss_lookup(false);
		ss_read(&now, &was);
		if (ss_dark && !dark) {
			ss_report_at = now_us() + SS_REPORT_FIRST_US;
		}
		ss_say(ss_dark ? (dark ? "dark" : "dark enter") : "lit", &now, &was);
		if (ss_dark && ss_report_on && now_us() >= ss_report_at) {
			ss_report();
			ss_report_at = now_us() + SS_REPORT_EVERY_US;
		}
		dark = ss_dark != 0;
		was = now;
	}
}

/* backlight.c: the screen went dark or came back (dark_wakers=1) */
void hakios_sleep_stats_dark(bool dark);
void
hakios_sleep_stats_dark(bool dark)
{
	ss_dark = dark ? 1 : 0;
	thread_wakeup(&ss_event);
}

/* BoardGPU.cpp, with the other drivers' threads */
void hakios_sleep_stats_start(void);
void
hakios_sleep_stats_start(void)
{
	static uint32_t on = 1, report = 0;
	thread_t thread;

	(void)PE_parse_boot_argn("sleep_stats", &on, sizeof(on));
	if (on == 0) {
		return;
	}
	/* sleep_report=1 (see the top of this file): needs the sleep statistics above; off otherwise */
	(void)PE_parse_boot_argn("sleep_report", &report, sizeof(report));
	ss_report_on = report != 0;
	if (ss_report_on) {
		hakios_say("sleepreport: on: 60 s dark, then every 300 s; reads only\n");
	}
	if (kernel_thread_start(ss_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
