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
 *    Source: vendor drivers/soc/qcom/rpm_stats.c with qcom,rpm-stats@c300000 of sm6150-pm.dtsi (reg 0xc300000 0x1000,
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
 * Reads only: no write to the AOP, RPMh, SMEM or a PMIC's register. Everything is mapped as the other drivers map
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
	ss_lookup(true);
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
		ss_say(ss_dark ? (dark ? "dark" : "dark enter") : "lit", &now, &was);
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
	static uint32_t on = 1;
	thread_t thread;

	(void)PE_parse_boot_argn("sleep_stats", &on, sizeof(on));
	if (on == 0) {
		return;
	}
	if (kernel_thread_start(ss_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
