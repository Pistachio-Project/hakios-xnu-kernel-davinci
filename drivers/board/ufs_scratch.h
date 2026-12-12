/*
 * The scratch writer of the kernel's own UFS driver: the first thing that ever writes to the phone's flash through
 * drivers/board/ufshc.c, and so written to be as hard to misuse as it can be. See Documentation/ufs-native.md, phase P1.
 *
 * What it does, in one line: writes blocks that say what they are (magic, their own absolute LBA, a generation, a
 * CRC-32) into the SCRATCH window only -- the last 64 MiB of the darwin partition, absolute blocks 15288315..15304698
 * of UFS LUN 0, 16384 blocks of 4 KiB, which nothing of iOS or of the var store uses -- reads every one back through
 * the driver's own read path and compares it. Nothing else of the flash is written, by this file's own check
 * (us_in_window(), before every write, whatever the driver below it would say) and by the driver's (ufshc_write_allowed()).
 *
 * Two boot-args (read by ufs_scratch_boot()):
 *
 *   ufs_scratch_test=1     the write test; only with ufs_native_write=1 (the gate says "scratch window only"), else
 *                          it says why not and writes nothing. Steps, each said in a line "ufs: scratch: ...":
 *                            1. the guard: the 2 blocks before and the 2 after the window, and the GPT's header and
 *                               entry-array CRCs, are read and their CRC-32s kept;
 *                            2. the area is looked at, every block: all zero, or one of ours (magic, its own LBA, a good
 *                               CRC). Anything else -- another program's data -- and nothing is written at all;
 *                            3. generation = the newest one found + 1;
 *                            4. queue depth 1: sizes 4 KiB to 1 MiB (1, 2, 4 ... 256 blocks), a few places a size (the
 *                               window's first and last blocks always among them), each written (alternating FUA and not),
 *                               read back at once and compared byte for byte;
 *                            5. queue depth 2, 4, 8, 16, 31 (as many as the driver offers slots, and the host gives
 *                               threads for): that many workers, each in a window's slice of its own, the same;
 *                            6. SYNCHRONIZE CACHE, then the whole window looked at again (nothing foreign may be in it),
 *                               and the guard again: if one CRC differs from step 1, the run FAILs.
 *   ufs_scratch_verify=1   reads only, no gate needed: for after a forced reset (a watchdog, a power cut) -- every block of
 *                          the window must be zero or a whole block of ours that was written for that place (a torn or
 *                          misplaced block is named), the GPT must be good; the generation's counts and the guard's
 *                          CRCs are said, to be compared by tools/ufs-check.sh with the line of the run before.
 *
 * The lines the tools read (davinci-data/tools/ufs-check.sh) -- keep their words:
 *   ufs: scratch: guard blocks=<c0>,<c1>,<c2>,<c3> gpt_header=<crc> gpt_entries=<crc> gpt=ok|BAD  (before / after / verify)
 *   ufs: scratch: area zero=<n> ours=<n> bad=<n> newest_generation=<g>
 *   ufs: scratch: REFUSED <why>
 *   ufs: scratch: sizes written ... ; qd<N> ...
 *   ufs: scratch: RESULT writes=<n> blocks=<n> mismatches=<n> guard=unchanged|CHANGED
 *   ufs: scratch: PASS | FAIL <why>        (ufs: scratch: verify: PASS | FAIL <why>)
 *
 * Everything the hardware does is behind struct ufs_scratch_ops, so workbench/ufs_scratch_test.c runs this file on the
 * host over a model of the disk that can drop, corrupt and misplace what it is given; in the kernel the ops are the
 * driver's ufshc_read() (LUN 0, byte offset = lba * 4096), ufshc_write(), ufshc_sync(), ufshc_write_allowed() and
 * ufshc_write_gate() (Documentation/ufs-native.md, "wiring"). It uses no library but memcpy/memcmp/memset.
 */
#ifndef _HAKIOS_UFS_SCRATCH_H_
#define _HAKIOS_UFS_SCRATCH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define US_BS            4096u                  /* the flash's block */
#define US_FIRST         15288315ull            /* the window: absolute LBA of LUN 0 (darwin's last 64 MiB) */
#define US_COUNT         16384u
#define US_LAST          (US_FIRST + US_COUNT - 1)      /* 15304698: the last block of the darwin partition */
#define US_MAX_BLOCKS    256u                   /* one write at most: 1 MiB */
#define US_MAGIC         0x48534b5343525443ull  /* what a block of ours begins with (ASCII, read as a number) */
#define US_MAX_QD        31u
#define US_REPEAT_PLACES 8u                     /* places a size is tried at, queue depth 1 */
#define US_ROUNDS        4u                     /* writes a worker does, queue depth > 1 */

struct ufs_scratch_ops {
	int (*read)(uint64_t lba, uint32_t blocks, void *buf);                        /* LUN 0, absolute; 0 or an error */
	int (*write)(uint64_t lba, uint32_t blocks, const void *buf, bool fua);       /* ufshc_write() */
	int (*sync)(void);                                                            /* ufshc_sync() */
	bool (*write_allowed)(uint64_t lba, uint32_t blocks);                         /* ufshc_write_allowed() */
	int gate;                                       /* ufshc_write_gate(): 0 off, 1 scratch, 2 data window */
	uint32_t slots;                                 /* how many commands the driver can have in flight */
	void *(*alloc)(size_t bytes);                   /* page-aligned, zeroed or not */
	void (*release)(void *p, size_t bytes);
	/* run fn(0..n-1, arg) at the same time, return when all are done; NULL: no queue depth above 1 */
	int (*parallel)(unsigned n, int (*fn)(unsigned worker, void *arg), void *arg);
	void (*log)(const char *format, ...);
};

#define US_SAY(ops, ...) ((ops)->log(__VA_ARGS__))
#define US_LL(x)         ((unsigned long long)(x))

/* ---- CRC-32 (the zlib one: what a GPT uses) ------------------------------------------------------------------ */

static uint32_t us_table[256];
static volatile bool us_table_ready;

static void
us_crc_init(void)
{
	if (us_table_ready) {
		return;
	}
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;

		for (int k = 0; k < 8; k++) {
			c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
		}
		us_table[i] = c;
	}
	us_table_ready = true;
}

static uint32_t
us_crc32(uint32_t crc, const void *data, size_t length)
{
	const uint8_t *p = data;

	crc = ~crc;
	while (length--) {
		crc = us_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	}
	return ~crc;
}

/* ---- a block that says what it is ---------------------------------------------------------------------------- */

/*
 * Layout of every 4 KiB block (little-endian):
 *    0  u64 magic          8  u64 absolute LBA        16 u32 generation     20 u32 sequence (the write's number)
 *   24  u32 block size     28 u32 CRC-32 of the whole block with this field 0         32.. a pattern from (LBA, generation)
 */
static void
us_put32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

static void
us_put64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

static uint32_t
us_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
us_get64(const uint8_t *p)
{
	return (uint64_t)us_get32(p) | (uint64_t)us_get32(p + 4) << 32;
}

static void
us_fill(uint8_t *b, uint64_t lba, uint32_t generation, uint32_t sequence)
{
	uint64_t x = (lba * 0x9e3779b97f4a7c15ull) ^ ((uint64_t)generation << 32) ^ 0x2545f4914f6cdd1dull;

	memset(b, 0, US_BS);
	us_put64(b, US_MAGIC);
	us_put64(b + 8, lba);
	us_put32(b + 16, generation);
	us_put32(b + 20, sequence);
	us_put32(b + 24, US_BS);
	for (unsigned i = 32; i < US_BS; i += 8) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		us_put64(b + i, x);
	}
	us_put32(b + 28, us_crc32(0, b, US_BS));
}

enum us_kind {
	US_ZERO,        /* all zero bytes */
	US_OURS,        /* magic, a good CRC, written for this place */
	US_MISPLACED,   /* a good block of ours, written for another place */
	US_TORN,        /* our magic, a bad CRC: a write that did not finish, or a flipped bit */
	US_FOREIGN,     /* anything else */
};

static enum us_kind
us_kind_of(const uint8_t *b, uint64_t lba, uint32_t *generation)
{
	bool zero = true;

	for (unsigned i = 0; i < US_BS; i += 8) {
		if (us_get64(b + i) != 0) {
			zero = false;
			break;
		}
	}
	if (zero) {
		return US_ZERO;
	}
	if (us_get64(b) != US_MAGIC || us_get32(b + 24) != US_BS) {
		return US_FOREIGN;
	}
	{
		uint8_t copy[US_BS];
		uint32_t crc = us_get32(b + 28);

		memcpy(copy, b, US_BS);
		us_put32(copy + 28, 0);
		if (us_crc32(0, copy, US_BS) != crc) {
			return US_TORN;
		}
	}
	if (generation != NULL) {
		*generation = us_get32(b + 16);
	}
	return us_get64(b + 8) == lba ? US_OURS : US_MISPLACED;
}

/* the one rule, kept here too: a write of n blocks at lba lies wholly in the scratch window (no overflow) */
static bool
us_in_window(uint64_t lba, uint32_t blocks)
{
	return blocks != 0 && blocks <= US_MAX_BLOCKS && lba >= US_FIRST && lba <= US_LAST && (uint64_t)blocks <= US_LAST - lba + 1;
}

/* ---- the guard: the blocks around the window and the GPT ----------------------------------------------------- */

struct us_guard {
	uint32_t crc[4];                /* FIRST-2, FIRST-1, LAST+1, LAST+2 */
	bool readable[4];
	uint32_t gpt_header, gpt_entries;
	bool gpt_ok;
};

static void
us_guard_read(const struct ufs_scratch_ops *ops, struct us_guard *g)
{
	static const int64_t offset[4] = { -2, -1, 1, 2 };
	uint8_t *b = ops->alloc(US_BS * 2);

	memset(g, 0, sizeof(*g));
	if (b == NULL) {
		return;
	}
	for (int i = 0; i < 4; i++) {
		uint64_t lba = offset[i] < 0 ? US_FIRST - (uint64_t)(-offset[i]) : US_LAST + (uint64_t)offset[i];

		g->readable[i] = ops->read(lba, 1, b) == 0;
		g->crc[i] = g->readable[i] ? us_crc32(0, b, US_BS) : 0;
	}
	/* the GPT of LUN 0, 4 KiB blocks: header in block 1, entries where it says */
	if (ops->read(1, 1, b) == 0 && memcmp(b, "EFI PART", 8) == 0) {
		uint32_t size = us_get32(b + 12), stored = us_get32(b + 16), count = us_get32(b + 80), esize = us_get32(b + 84);
		uint64_t at = us_get64(b + 72);

		if (size >= 92 && size <= US_BS && count != 0 && esize >= 128 && esize <= 1024 && count <= 1024) {
			uint8_t hdr[US_BS];

			memcpy(hdr, b, size);
			us_put32(hdr + 16, 0);
			g->gpt_header = us_crc32(0, hdr, size);
			if (g->gpt_header == stored) {
				uint32_t bytes = count * esize, blocks = (bytes + US_BS - 1) / US_BS, entries_crc = us_get32(b + 88);
				uint8_t *e = ops->alloc((size_t)blocks * US_BS);

				if (e != NULL && ops->read(at, blocks, e) == 0) {
					g->gpt_entries = us_crc32(0, e, bytes);
					g->gpt_ok = g->gpt_entries == entries_crc;
				}
				if (e != NULL) {
					ops->release(e, (size_t)blocks * US_BS);
				}
			}
		}
	}
	ops->release(b, US_BS * 2);
}

static void
us_guard_say(const struct ufs_scratch_ops *ops, const char *when, const struct us_guard *g)
{
	US_SAY(ops, "ufs: scratch: guard %s blocks=%08x%s,%08x%s,%08x%s,%08x%s gpt_header=%08x gpt_entries=%08x gpt=%s\n", when,
	    g->crc[0], g->readable[0] ? "" : "(unreadable)", g->crc[1], g->readable[1] ? "" : "(unreadable)",
	    g->crc[2], g->readable[2] ? "" : "(unreadable)", g->crc[3], g->readable[3] ? "" : "(unreadable)",
	    g->gpt_header, g->gpt_entries, g->gpt_ok ? "ok" : "BAD");
}

static bool
us_guard_same(const struct us_guard *a, const struct us_guard *b)
{
	return memcmp(a->crc, b->crc, sizeof(a->crc)) == 0 && memcmp(a->readable, b->readable, sizeof(a->readable)) == 0 &&
	    a->gpt_header == b->gpt_header && a->gpt_entries == b->gpt_entries && a->gpt_ok == b->gpt_ok;
}

/* ---- the window, looked at ----------------------------------------------------------------------------------- */

struct us_area {
	uint32_t zero, ours, misplaced, torn, foreign, read_errors, newest;
};

static void
us_scan(const struct ufs_scratch_ops *ops, struct us_area *a)
{
	uint8_t *b = ops->alloc((size_t)US_MAX_BLOCKS * US_BS);

	memset(a, 0, sizeof(*a));
	if (b == NULL) {
		a->read_errors = US_COUNT;
		return;
	}
	for (uint32_t at = 0; at < US_COUNT; at += US_MAX_BLOCKS) {
		if (ops->read(US_FIRST + at, US_MAX_BLOCKS, b) != 0) {
			a->read_errors += US_MAX_BLOCKS;
			continue;
		}
		for (uint32_t i = 0; i < US_MAX_BLOCKS; i++) {
			uint32_t g = 0;

			switch (us_kind_of(b + (size_t)i * US_BS, US_FIRST + at + i, &g)) {
			case US_ZERO: a->zero++; break;
			case US_OURS: a->ours++; a->newest = g > a->newest ? g : a->newest; break;
			case US_MISPLACED: a->misplaced++; break;
			case US_TORN: a->torn++; break;
			default: a->foreign++; break;
			}
		}
	}
	ops->release(b, (size_t)US_MAX_BLOCKS * US_BS);
}

static uint32_t
us_bad(const struct us_area *a)
{
	return a->misplaced + a->torn + a->foreign + a->read_errors;
}

static void
us_area_say(const struct ufs_scratch_ops *ops, const struct us_area *a)
{
	US_SAY(ops, "ufs: scratch: area zero=%u ours=%u bad=%u (misplaced=%u torn=%u foreign=%u unreadable=%u) newest_generation=%u\n",
	    a->zero, a->ours, us_bad(a), a->misplaced, a->torn, a->foreign, a->read_errors, a->newest);
}

/* ---- the write test ------------------------------------------------------------------------------------------ */

struct us_tally {
	uint32_t writes, blocks, mismatches, errors;
};

struct us_run {
	const struct ufs_scratch_ops *ops;
	uint32_t generation;
	volatile uint32_t sequence;
	struct us_tally worker[US_MAX_QD];
	uint32_t slice;                 /* blocks in a worker's slice of the window */
};

static uint64_t
us_next(uint64_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 7;
	*x ^= *x << 17;
	return *x;
}

/* one write of n blocks at lba, then its read-back: false, and counted, if either fails or what came back differs */
static void
us_write_check(struct us_run *r, struct us_tally *t, uint64_t lba, uint32_t n, bool fua, uint8_t *wbuf, uint8_t *rbuf)
{
	const struct ufs_scratch_ops *ops = r->ops;
	uint32_t seq = __atomic_add_fetch(&r->sequence, 1, __ATOMIC_RELAXED);

	/* two checks before any byte leaves: this file's own window, then the driver's */
	if (!us_in_window(lba, n) || !ops->write_allowed(lba, n)) {
		t->errors++;
		US_SAY(ops, "ufs: scratch: write of %u blocks at %llu is outside what may be written: NOT sent\n", n, US_LL(lba));
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		us_fill(wbuf + (size_t)i * US_BS, lba + i, r->generation, seq);
	}
	t->writes++;
	t->blocks += n;
	if (ops->write(lba, n, wbuf, fua) != 0) {
		t->errors++;
		US_SAY(ops, "ufs: scratch: write of %u blocks at %llu FAILED\n", n, US_LL(lba));
		return;
	}
	memset(rbuf, 0xa5, (size_t)n * US_BS);
	if (ops->read(lba, n, rbuf) != 0) {
		t->errors++;
		US_SAY(ops, "ufs: scratch: read-back of %u blocks at %llu FAILED\n", n, US_LL(lba));
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (memcmp(wbuf + (size_t)i * US_BS, rbuf + (size_t)i * US_BS, US_BS) != 0) {
			t->mismatches++;
			if (t->mismatches <= 8) {
				US_SAY(ops, "ufs: scratch: MISMATCH at block %llu (write of %u at %llu, generation %u)\n", US_LL(lba + i), n,
				    US_LL(lba), r->generation);
			}
		}
	}
}

static int
us_worker(unsigned w, void *arg)
{
	struct us_run *r = arg;
	uint8_t *wbuf = r->ops->alloc((size_t)US_MAX_BLOCKS * US_BS), *rbuf = r->ops->alloc((size_t)US_MAX_BLOCKS * US_BS);
	uint64_t x = 0x9e3779b97f4a7c15ull * (w + 1) ^ r->generation;
	uint64_t base = US_FIRST + (uint64_t)w * r->slice;

	if (wbuf == NULL || rbuf == NULL) {
		r->worker[w].errors++;
	} else {
		for (unsigned round = 0; round < US_ROUNDS; round++) {
			uint32_t n = 1u << (us_next(&x) % 9);           /* 1 .. 256 blocks */
			uint64_t at = base + us_next(&x) % (r->slice - n + 1);

			us_write_check(r, &r->worker[w], at, n, round & 1, wbuf, rbuf);
		}
	}
	if (wbuf != NULL) {
		r->ops->release(wbuf, (size_t)US_MAX_BLOCKS * US_BS);
	}
	if (rbuf != NULL) {
		r->ops->release(rbuf, (size_t)US_MAX_BLOCKS * US_BS);
	}
	return 0;
}

/* 0: PASS; 1: refused, nothing written; 2: FAIL */
static int
ufs_scratch_write_test(const struct ufs_scratch_ops *ops)
{
	struct us_guard before, after;
	struct us_area area, area_after;
	struct us_run *r;
	struct us_tally total = { 0, 0, 0, 0 };
	uint8_t *wbuf, *rbuf;
	uint64_t x;
	const char *why = NULL;

	us_crc_init();
	if (ops->gate != 1) {
		US_SAY(ops, "ufs: scratch: REFUSED ufs_native_write=%d: the scratch test needs ufs_native_write=1 (nothing written)\n", ops->gate);
		return 1;
	}
	us_guard_read(ops, &before);
	us_guard_say(ops, "before", &before);
	if (!before.gpt_ok) {
		US_SAY(ops, "ufs: scratch: REFUSED the GPT is not good before the first write (nothing written)\n");
		return 1;
	}
	us_scan(ops, &area);
	us_area_say(ops, &area);
	if (us_bad(&area) != 0) {
		US_SAY(ops, "ufs: scratch: REFUSED the scratch area holds something that is neither zero nor ours: %u blocks (nothing written)\n",
		    us_bad(&area));
		return 1;
	}
	r = ops->alloc(sizeof(*r));
	wbuf = ops->alloc((size_t)US_MAX_BLOCKS * US_BS);
	rbuf = ops->alloc((size_t)US_MAX_BLOCKS * US_BS);
	if (r == NULL || wbuf == NULL || rbuf == NULL) {
		US_SAY(ops, "ufs: scratch: REFUSED no memory (nothing written)\n");
		return 1;
	}
	memset(r, 0, sizeof(*r));
	r->ops = ops;
	r->generation = area.newest + 1;
	x = 0x2545f4914f6cdd1dull ^ r->generation;
	US_SAY(ops, "ufs: scratch: generation %u, window blocks %llu..%llu, gate %d, slots %u\n", r->generation, US_LL(US_FIRST), US_LL(US_LAST),
	    ops->gate, ops->slots);

	/* queue depth 1: every size, the window's first and last blocks and some places between */
	for (uint32_t n = 1; n <= US_MAX_BLOCKS; n <<= 1) {
		struct us_tally t = { 0, 0, 0, 0 };

		for (unsigned k = 0; k < US_REPEAT_PLACES; k++) {
			uint64_t at = k == 0 ? US_FIRST : k == 1 ? US_LAST + 1 - n : US_FIRST + us_next(&x) % (US_COUNT - n + 1);

			us_write_check(r, &t, at, n, k & 1, wbuf, rbuf);
		}
		US_SAY(ops, "ufs: scratch: sizes written %u KiB: writes=%u mismatches=%u errors=%u\n", n * 4, t.writes, t.mismatches, t.errors);
		total.writes += t.writes;
		total.blocks += t.blocks;
		total.mismatches += t.mismatches;
		total.errors += t.errors;
	}
	/* queue depth above 1: workers in slices of their own */
	for (unsigned qd = 2; qd <= US_MAX_QD && ops->parallel != NULL && qd <= ops->slots; qd = qd == 2 ? 4 : qd == 4 ? 8 : qd == 8 ? 16 : 31) {
		struct us_tally t = { 0, 0, 0, 0 };

		memset(r->worker, 0, sizeof(r->worker));
		r->slice = US_COUNT / qd;
		if (ops->parallel(qd, us_worker, r) != 0) {
			t.errors++;
		}
		for (unsigned w = 0; w < qd; w++) {
			t.writes += r->worker[w].writes;
			t.blocks += r->worker[w].blocks;
			t.mismatches += r->worker[w].mismatches;
			t.errors += r->worker[w].errors;
		}
		US_SAY(ops, "ufs: scratch: qd%u writes=%u mismatches=%u errors=%u\n", qd, t.writes, t.mismatches, t.errors);
		total.writes += t.writes;
		total.blocks += t.blocks;
		total.mismatches += t.mismatches;
		total.errors += t.errors;
		if (qd == 31) {
			break;
		}
	}
	if (ops->parallel == NULL || ops->slots < 2) {
		US_SAY(ops, "ufs: scratch: queue depth above 1 not tried (parallel=%s, slots=%u)\n", ops->parallel ? "yes" : "none", ops->slots);
	}
	if (ops->sync() != 0) {
		total.errors++;
		US_SAY(ops, "ufs: scratch: SYNCHRONIZE CACHE FAILED\n");
	}
	us_scan(ops, &area_after);
	us_area_say(ops, &area_after);
	us_guard_read(ops, &after);
	us_guard_say(ops, "after", &after);
	US_SAY(ops, "ufs: scratch: RESULT writes=%u blocks=%u mismatches=%u errors=%u guard=%s\n", total.writes, total.blocks, total.mismatches,
	    total.errors, us_guard_same(&before, &after) ? "unchanged" : "CHANGED");
	if (!us_guard_same(&before, &after)) {
		why = "the guard changed: something outside the window was written";
	} else if (us_bad(&area_after) != 0) {
		why = "the window holds a block that is neither zero nor whole and ours";
	} else if (total.mismatches != 0) {
		why = "read-back differs from what was written";
	} else if (total.errors != 0) {
		why = "a command failed";
	} else if (total.writes == 0) {
		why = "nothing was written";
	}
	ops->release(r, sizeof(*r));
	ops->release(wbuf, (size_t)US_MAX_BLOCKS * US_BS);
	ops->release(rbuf, (size_t)US_MAX_BLOCKS * US_BS);
	if (why != NULL) {
		US_SAY(ops, "ufs: scratch: FAIL %s\n", why);
		return 2;
	}
	US_SAY(ops, "ufs: scratch: PASS\n");
	return 0;
}

/* ---- verify only: after a forced reset ----------------------------------------------------------------------- */

static int
ufs_scratch_verify(const struct ufs_scratch_ops *ops)
{
	struct us_guard g;
	struct us_area a;

	us_crc_init();
	us_guard_read(ops, &g);
	us_guard_say(ops, "verify", &g);
	us_scan(ops, &a);
	us_area_say(ops, &a);
	if (!g.gpt_ok) {
		US_SAY(ops, "ufs: scratch: verify: FAIL the GPT is not good\n");
		return 2;
	}
	if (us_bad(&a) != 0) {
		US_SAY(ops, "ufs: scratch: verify: FAIL %u blocks of the window are torn, misplaced, foreign or unreadable\n", us_bad(&a));
		return 2;
	}
	US_SAY(ops, "ufs: scratch: verify: PASS\n");
	return 0;
}

/*
 * The boot-args: ufs_scratch_test=1 (a write, if ufs_native_write=1), ufs_scratch_verify=1 (reads only; runs first, so a
 * run that does both looks at what the last boot left before it writes more). Returns 0 if nothing was asked or all passed.
 */
/* (PE_parse_boot_argn() is the kernel's own, declared by what includes this file) */

static int
ufs_scratch_boot(const struct ufs_scratch_ops *ops)
{
	uint32_t test = 0, verify = 0;
	int result = 0;

	PE_parse_boot_argn("ufs_scratch_test", &test, sizeof(test));
	PE_parse_boot_argn("ufs_scratch_verify", &verify, sizeof(verify));
	if (verify != 0) {
		result = ufs_scratch_verify(ops);
	}
	if (test != 0) {
		int t = ufs_scratch_write_test(ops);

		result = result != 0 ? result : t;
	}
	return result;
}

#endif /* _HAKIOS_UFS_SCRATCH_H_ */
