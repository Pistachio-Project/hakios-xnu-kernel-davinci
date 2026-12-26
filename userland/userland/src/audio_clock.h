/*
 * The part of libhakios.dylib's audio clock patch (inject_audioclock.c, audio_clock_patch) that does not need Darwin: finding the
 * places in CoreAudio, AudioToolbox, AudioToolboxCore and caulk that take the host clock for Apple's 24 MHz, and
 * writing the new values through a page opener it is given. Header only, so that workbench/audio_clock_test.c builds
 * it on the host and runs it over synthetic code and a synthetic Mach-O image.
 *
 * Why. iOS 27's CoreAudio hard-codes the A-series counter: mach_absolute_time() ticks are 24 MHz, so ticks -> ns is
 * ticks * 125 / 3 (mach_timebase_info 125/3) and ns -> ticks ticks * 3 / 125; the I/O clock's nominal ticks per frame
 * is 24000000.0 / rate (544.2176870748299 = 24000 / 44.1 with no clock). This phone's counter is 19.2 MHz
 * (mach_timebase_info 625/12), so every HAL sleep is 0.8 of its length and the I/O cycle runs short: the speaker
 * stutters (logs/223150-run.log: 817 cycles of 938 in 5 s).
 *
 * What is looked for, in code, all of it exact (a pattern that does not match to the last bit is left alone):
 *
 *   ticks -> ns   movz wR,#125 ... mul xL,xA,xR / umulh xH,xA,xR ... movz w2,#3 ; movz x3,#0 ; bl ___udivti3
 *                 (the 128-bit product of the ticks and 125, divided by 3). The compiler shares one wR over several
 *                 divides (CoreAudio 22c41d6d8: three), so one site is the movz and every divide that follows it with
 *                 the multiplier of its own: all of them are changed together (movz wR,#N ; movz w2,#D), or none.
 *                 R is not allowed another use in between (a read of it, a store of it): the site is left alone.
 *   ns -> ticks   movz wK,#3 ; umulh x1,xA,xK ; add x0,xA,xA,lsl #1 (either order) ; movz w2,#125 ; movz x3,#0 ; bl
 *                 (the product of the ns and 3 divided by 125; the low half is made by an add, not a mul): the 3 is
 *                 made D, the add becomes mul x0,xA,xK, the 125 is made N.
 *   doubles       24000000.0, 1/24000000.0 and 544.2176870748299, aligned, in __TEXT,__const and __TEXT,__literal8.
 *                 24000.0 is left alone (24 kHz is also a sample rate).
 *
 * The scale is that of the real timebase: N/D = numer/denom of mach_timebase_info (625/12 here: 1e9 ns divided by a
 * 19.2 MHz counter), so ticks -> ns is ticks * N / D and the host clock is 1e9 * D / N = 19200000.0 Hz. Only 625/12
 * has been looked at (AC_TESTED_*); inject_audioclock.c leaves any other timebase alone.
 */
#ifndef AUDIO_CLOCK_H
#define AUDIO_CLOCK_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AC_OLD_NUMER     125u
#define AC_OLD_DENOM     3u
#define AC_TESTED_NUMER  625u
#define AC_TESTED_DENOM  12u
#define AC_WINDOW        24u        /* instructions after a movz #125 in which its divides are looked for */
#define AC_LIFE          1024u      /* and in which a callee-saved one must be seen to its end (reloaded, or a return) */

#define AC_BITS_24E6     UINT64_C(0x4176e36000000000)      /* 24000000.0 */
#define AC_BITS_INV24E6  UINT64_C(0x3e665e9f80f29212)      /* 1 / 24000000.0 */
#define AC_BITS_PERFRAME UINT64_C(0x408101bdd2b89940)      /* 544.2176870748299, 24000 / 44.1 */

enum ac_kind { AC_TICKS_TO_NS = 1, AC_NS_TO_TICKS = 2, AC_DOUBLE = 3 };

/* one change: `size` bytes (4: an instruction, 8: a double) at `addr` that must hold `old` and are to hold `value` */
struct ac_edit {
	uintptr_t addr;
	uint64_t  old;
	uint64_t  value;
	uint32_t  site;         /* edits of one site are made together */
	uint8_t   size;
	uint8_t   kind;
	uint8_t   done;
};

struct ac_counts {
	unsigned ticks_to_ns;   /* sites (movz #125 that feed divides by 3), the divides themselves are counted below */
	unsigned divides;
	unsigned ns_to_ticks;
	unsigned left_alone;    /* a movz #125 with a mul by it and a divide, but another use of its register */
	unsigned doubles[3];    /* 24e6, 1/24e6, per-frame */
};

/* ---- instruction forms ------------------------------------------------------------------------ */

#define AC_X3_ZERO   0xd2800003u    /* movz x3,#0 */
#define AC_MOVZ_W(r, imm)   (0x52800000u | ((uint32_t)(imm) << 5) | (r))
#define AC_IS_BL(x)         (((x) >> 26) == 0x25u)

static inline int
ac_is_movz_w(uint32_t x, uint32_t imm, unsigned *rd)
{
	if ((x & 0xffe00000u) != 0x52800000u || ((x >> 5) & 0xffffu) != imm) {
		return 0;
	}
	*rd = x & 31u;
	return 1;
}

/* mul xd,xn,xm (MADD with xzr) and umulh xd,xn,xm: the register that is not `r` is the other factor */
static inline int
ac_mul_by(uint32_t x, unsigned r, int high)
{
	const uint32_t want = high ? 0x9bc07c00u : 0x9b007c00u;
	const unsigned rn = (x >> 5) & 31u, rm = (x >> 16) & 31u;

	return (x & 0xffe0fc00u) == want && ((rm == r) != (rn == r));
}

/* blr and the pointer-authenticated blraa, blrab, blraaz, blrabz (arm64e: the cache's indirect calls are blraa) */
static inline int
ac_is_call_reg(uint32_t x)
{
	return (x & 0xfffffc1fu) == 0xd63f0000u || (x & 0xfefff800u) == 0xd63f0800u;
}

/* b.cond, cbz, cbnz, tbz, tbnz */
static inline int
ac_is_cond_branch(uint32_t x)
{
	return (x & 0xff000010u) == 0x54000000u || (x & 0x7e000000u) == 0x34000000u || (x & 0x7e000000u) == 0x36000000u;
}

/* a return or a jump to a register: br, braa(z), brab(z), ret, retaa, retab, eret (all of the 0xd6/0xd7 class but the calls) */
static inline int
ac_is_ret_or_jump(uint32_t x)
{
	return (x & 0xfe000000u) == 0xd6000000u && !ac_is_call_reg(x);
}

/* a branch that ends the straight-line code a site is looked for in (bl does not: a divide is a call) */
static inline int
ac_ends_block(uint32_t x)
{
	return ((x >> 26) == 0x05u)                     /* b */
	       || ac_is_ret_or_jump(x)                  /* ret, retab, br, braa, ... */
	       || ac_is_cond_branch(x);
}

/*
 * What the instruction `x` does to the register `r` that holds 125 (the multiplies and divides of the site are taken
 * out before this is asked): 0 nothing, 1 reads it (the site is not what it seems), 2 overwrites it (nothing after is
 * of this site), 3 a call that a caller-saved register does not live through. Decoded by class, because bits 9:5 and
 * 20:16 are immediates in half of the encodings; what it cannot tell is taken for a read, which leaves the site alone.
 */
static inline int
ac_touches(uint32_t x, unsigned r)
{
	const unsigned rd = x & 31u, rn = (x >> 5) & 31u, rm = (x >> 16) & 31u, ra = (x >> 10) & 31u;
	const unsigned op0 = (x >> 25) & 15u;

	if ((x >> 26) == 0x25u || ac_is_call_reg(x)) {                       /* bl, blr, blraa, blrab, blraaz, blrabz */
		if ((x >> 26) != 0x25u && (rn == r || (((x >> 24) & 1u) != 0 && rd == r))) {        /* the target, or blraa's modifier */
			return 1;
		}
		return r <= 18u ? 3 : 0;
	}
	if (((x & 0x7e000000u) == 0x34000000u || (x & 0x7e000000u) == 0x36000000u) && rd == r) {    /* cbz, tbz of it */
		return 1;
	}
	if ((op0 & 14u) == 8u) {                                /* data processing, immediate */
		const unsigned sub = (x >> 23) & 7u;

		if (sub < 2u) {                                 /* adr, adrp */
			return rd == r ? 2 : 0;
		}
		if (sub == 5u) {                                /* movz, movn, movk */
			if (rd != r) {
				return 0;
			}
			return ((x >> 29) & 3u) == 3u ? 1 : 2;  /* movk keeps the rest of the register */
		}
		if (rn == r || (sub == 7u && rm == r)) {
			return 1;
		}
		return rd == r ? 2 : 0;
	}
	if ((op0 & 14u) == 10u) {                               /* branches */
		if ((x & 0xfe000000u) == 0xd6000000u) {
			return rn == r ? 1 : 0;
		}
		return 0;
	}
	if ((op0 & 5u) == 4u) {                                 /* loads and stores */
		const int vector = (x >> 26) & 1u, pair = (x & 0x3a000000u) == 0x28000000u, load = (x >> 22) & 1u;

		if (rn == r) {
			return 1;
		}
		if ((x & 0x3b200c00u) == 0x38200800u && rm == r) {      /* register offset */
			return 1;
		}
		if (!vector && (rd == r || (pair && ra == r))) {
			return load ? 2 : 1;
		}
		return 0;
	}
	if ((op0 & 7u) == 5u) {                                 /* data processing, register */
		if (rn == r || rm == r || (((x >> 24) & 0x1fu) == 0x1bu && ra == r)) {
			return 1;
		}
		return rd == r ? 2 : 0;
	}
	return (rn == r || rd == r) ? 1 : 0;                    /* floating point, SIMD, system: not told apart */
}

/*
 * Scan `n` instructions at `w` (which are at the address `base`) and append the edits for numer/denom to `out` (at most
 * `max`; the counts go on). Returns the number of edits appended. `site` numbers the sites, from *site.
 */
static size_t
ac_scan_code(const uint32_t *w, size_t n, uintptr_t base, uint32_t numer, uint32_t denom, struct ac_edit *out,
    size_t max, uint32_t *site, struct ac_counts *counts)
{
	size_t used = 0;

	for (size_t i = 0; i < n; i++) {
		unsigned r;

		/* ticks -> ns */
		if (ac_is_movz_w(w[i], AC_OLD_NUMER, &r) && r != 2 && r != 3) {
			size_t divide[AC_WINDOW], found = 0, j;
			unsigned pending = 0;
			int clean = 1, ended = 0;
			const int saved = r >= 19u && r <= 28u;        /* callee-saved: lives through calls and branches */
			const size_t end = (i + 1 + AC_WINDOW < n) ? i + 1 + AC_WINDOW : n;

			for (j = i + 1; j < end; j++) {
				const uint32_t x = w[j];

				if (ac_mul_by(x, r, 0)) {
					pending |= 1u;
					continue;
				}
				if (ac_mul_by(x, r, 1)) {
					pending |= 2u;
					continue;
				}
				if (x == AC_MOVZ_W(2, AC_OLD_DENOM) && pending == 3u && j + 2 < n && w[j + 1] == AC_X3_ZERO &&
				    AC_IS_BL(w[j + 2])) {
					divide[found++] = j;
					pending = 0;
					j += 2;
					if (r <= 18u) {
						break;      /* the call took a caller-saved register with it */
					}
					continue;
				}
				if (ac_ends_block(x)) {
					/*
					 * A callee-saved register goes on past a conditional branch (CADeprecated::Task::Run,
					 * AudioToolbox 1b29531c0: movz w23,#125 ... b.ne ... the divide); anything else ends it.
					 */
					if (saved && ac_is_cond_branch(x) && ac_touches(x, r) == 0) {
						continue;
					}
					ended = !saved || ac_is_ret_or_jump(x);
					break;
				}
				const int t = ac_touches(x, r);

				if (t == 1) {
					clean = 0;
					break;
				}
				if (t >= 2) {
					ended = 1;
					break;
				}
			}
			if (pending != 0 && found != 0) {
				clean = 0;      /* a multiply by it that no divide by 3 follows */
			}
			/*
			 * A callee-saved register can be read again after the window, on any path of the function: every
			 * instruction up to where it is loaded again (the epilogue's ldp) or the function returns must leave it
			 * alone, or the site is (a 125 that became 625 with no 3 that became 12 would be a wrong clock).
			 */
			if (saved && found != 0 && clean && !ended) {
				const size_t life = (j + AC_LIFE < n) ? j + AC_LIFE : n;
				size_t k;

				for (k = j; k < life; k++) {
					const int t = ac_touches(w[k], r);

					if (t == 1) {
						clean = 0;
						break;
					}
					if (t >= 2 || ac_is_ret_or_jump(w[k])) {
						break;
					}
				}
				if (k == life) {
					clean = 0;      /* not seen to its end */
				}
			}
			if (found == 0) {
				continue;
			}
			if (!clean) {
				counts->left_alone++;
				continue;
			}
			if (numer > 0xffffu || denom > 0xffffu) {
				continue;
			}
			counts->ticks_to_ns++;
			counts->divides += (unsigned)found;
			for (size_t k = 0; k <= found; k++) {
				const size_t at = (k == 0) ? i : divide[k - 1];
				const uint32_t newer = (k == 0) ? AC_MOVZ_W(r, numer) : AC_MOVZ_W(2, denom);

				if (used < max) {
					out[used].addr = base + 4 * at;
					out[used].old = w[at];
					out[used].value = newer;
					out[used].site = *site;
					out[used].size = 4;
					out[used].kind = AC_TICKS_TO_NS;
					out[used].done = 0;
					used++;
				}
			}
			(*site)++;
			continue;
		}

		/* ns -> ticks: movz wK,#3 ; (umulh x1,xA,xK ; add x0,xA,xA,lsl #1) ; movz w2,#125 ; movz x3,#0 ; bl */
		if (ac_is_movz_w(w[i], AC_OLD_DENOM, &r) && r != 0 && r != 1 && r != 2 && r != 3 && i + 5 < n &&
		    w[i + 3] == AC_MOVZ_W(2, AC_OLD_NUMER) && w[i + 4] == AC_X3_ZERO && AC_IS_BL(w[i + 5])) {
			size_t add_at = 0;
			unsigned src = 32;

			for (unsigned v = 0; v < 2; v++) {
				const uint32_t um = w[i + 1 + v], ad = w[i + 2 - v];
				const unsigned rn = (um >> 5) & 31u;

				if ((um & 0xfffffc1fu) == (0x9bc07c01u | ((uint32_t)r << 16)) && rn != r &&
				    ad == (0x8b000400u | ((uint32_t)rn << 16) | ((uint32_t)rn << 5))) {
					src = rn;
					add_at = i + 2 - v;
				}
			}
			if (src == 32 || numer > 0xffffu || denom > 0xffffu) {
				continue;
			}
			{
				const uint32_t mul = 0x9b007c00u | ((uint32_t)r << 16) | ((uint32_t)src << 5);   /* mul x0,xA,xK */
				const size_t at[3] = { i, add_at, i + 3 };
				const uint32_t value[3] = { AC_MOVZ_W(r, denom), mul, AC_MOVZ_W(2, numer) };

				counts->ns_to_ticks++;
				for (unsigned k = 0; k < 3; k++) {
					if (used < max) {
						out[used].addr = base + 4 * at[k];
						out[used].old = w[at[k]];
						out[used].value = value[k];
						out[used].site = *site;
						out[used].size = 4;
						out[used].kind = AC_NS_TO_TICKS;
						out[used].done = 0;
						used++;
					}
				}
				(*site)++;
			}
		}
	}
	return used;
}

/* the doubles of a constant section (`base` is its address; aligned by 8 only when the address is) */
static size_t
ac_scan_doubles(const uint8_t *p, size_t n, uintptr_t base, uint32_t numer, uint32_t denom, struct ac_edit *out, size_t max,
    uint32_t *site, struct ac_counts *counts)
{
	const double hz = 1e9 * (double)denom / (double)numer;     /* the host clock: 19200000.0 for 625/12 */
	const double inverse = 1.0 / hz;
	const double per_frame = hz / 44100.0;
	uint64_t new_bits[3];
	size_t used = 0;

	memcpy(&new_bits[0], &hz, 8);
	memcpy(&new_bits[1], &inverse, 8);
	memcpy(&new_bits[2], &per_frame, 8);
	for (size_t off = (8 - (base & 7u)) & 7u; off + 8 <= n; off += 8) {
		uint64_t v;
		unsigned k;

		memcpy(&v, p + off, 8);
		k = (v == AC_BITS_24E6) ? 0 : (v == AC_BITS_INV24E6) ? 1 : (v == AC_BITS_PERFRAME) ? 2 : 3;
		if (k == 3) {
			continue;
		}
		counts->doubles[k]++;
		if (used < max) {
			out[used].addr = base + off;
			out[used].old = v;
			out[used].value = new_bits[k];
			out[used].site = (*site)++;
			out[used].size = 8;
			out[used].kind = AC_DOUBLE;
			out[used].done = 0;
			used++;
		}
	}
	return used;
}

/* ---- the sections of an image in memory --------------------------------------------------------- */

struct ac_mach_header { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct ac_segment {
	uint32_t cmd, cmdsize;
	char     segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
struct ac_section_hdr {
	char     sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};

struct ac_section {
	const uint8_t *p;
	size_t         n;
	uintptr_t      addr;
	int            code;        /* instructions (1), or constants (0) */
};

/*
 * __TEXT's code sections and its __const and __literal8, of the 64-bit Mach-O image whose header is at `mh` (in memory,
 * at its slid address: section addresses are taken relative to __TEXT's). At most `max` sections; returns how many.
 * *prot is __TEXT's initial protection (r-x), which its pages get back after they were written.
 */
static size_t
ac_sections(const void *mh, struct ac_section *out, size_t max, uint32_t *prot)
{
	const struct ac_mach_header *h = mh;
	const uint8_t *c = (const uint8_t *)(h + 1);
	size_t used = 0;

	if (h->magic != 0xfeedfacfu) {
		return 0;
	}
	for (uint32_t i = 0; i < h->ncmds; i++, c += ((const uint32_t *)c)[1]) {
		const struct ac_segment *s = (const struct ac_segment *)c;
		const struct ac_section_hdr *sec = (const struct ac_section_hdr *)(s + 1);

		if (s->cmd != 0x19u || strncmp(s->segname, "__TEXT", 16) != 0) {
			continue;
		}
		*prot = s->initprot;
		for (uint32_t k = 0; k < s->nsects; k++, sec++) {
			const int is_code = (sec->flags & 0x80000400u) != 0 && (sec->flags & 0xffu) != 8u;     /* not the stubs */
			const int is_const = strncmp(sec->sectname, "__const", 16) == 0 || strncmp(sec->sectname, "__literal8", 16) == 0;

			if (sec->size == 0 || (!is_code && !is_const) || strncmp(sec->segname, "__TEXT", 16) != 0 ||
			    sec->addr < s->vmaddr || sec->addr - s->vmaddr + sec->size > s->vmsize) {
				continue;
			}
			if (used < max) {
				out[used].p = (const uint8_t *)mh + (sec->addr - s->vmaddr);
				out[used].n = (size_t)sec->size;
				out[used].addr = (uintptr_t)out[used].p;
				out[used].code = is_code;
				used++;
			}
		}
		break;
	}
	return used;
}

/* ---- writing ---------------------------------------------------------------------------------------- */

/*
 * How the edits are written. open() makes `page` (page_size, aligned) writable and never executable, close() puts it back
 * as it was (and makes the processor see what was written); both return 0 on success.
 *
 * A site (the edits that carry one number) is written whole or not at all: a site with a word that is not what it was,
 * or an edit on a page that could not be opened, is not written, and a site that was begun is put back.
 * `done` of an edit: 0 not yet, 1 written, 2 to be put back, 3 left alone (a word of its site was not as expected),
 * 4 left alone (its page could not be opened), 5 put back.
 */
struct ac_ops {
	size_t page_size;
	int  (*open)(void *ctx, uintptr_t page);
	int  (*close)(void *ctx, uintptr_t page);
};

struct ac_result {
	unsigned pages;         /* pages opened (and closed) */
	unsigned open_failed;   /* pages that could not be opened */
	unsigned close_failed;  /* pages that could not be put back: left readable and writable, not executable */
	unsigned mismatched;    /* sites not written for a word that was not as expected */
	unsigned rolled_back;   /* sites begun and put back */
};

static uint64_t
ac_load(const struct ac_edit *e)
{
	uint64_t v = 0;

	memcpy(&v, (const void *)e->addr, e->size);
	return v;
}

static void
ac_store(const struct ac_edit *e, uint64_t v)
{
	memcpy((void *)e->addr, &v, e->size);
}

/* every edit with a `from` in `done` and on the page of edit i is written as `to` (in the same open page); returns whether opened */
static int
ac_page(const struct ac_ops *ops, void *ctx, struct ac_edit *e, size_t n, size_t i, uint8_t from, uint8_t to, int new_value,
    struct ac_result *res)
{
	const uintptr_t page = e[i].addr & ~(uintptr_t)(ops->page_size - 1);

	if (ops->open(ctx, page) != 0) {
		res->open_failed++;
		for (size_t k = 0; from == 0 && k < n; k++) {
			if (e[k].done == 0 && (e[k].addr & ~(uintptr_t)(ops->page_size - 1)) == page) {
				e[k].done = 4;
			}
		}
		return 0;
	}
	for (size_t k = 0; k < n; k++) {
		if (e[k].done == from && (e[k].addr & ~(uintptr_t)(ops->page_size - 1)) == page) {
			ac_store(&e[k], new_value ? e[k].value : e[k].old);
			e[k].done = to;
		}
	}
	if (ops->close(ctx, page) != 0) {
		res->close_failed++;
	}
	res->pages++;
	return 1;
}

static void
ac_apply(const struct ac_ops *ops, void *ctx, struct ac_edit *e, size_t n, struct ac_result *res)
{
	/* a site with a word that is not what it was is left alone, all of it */
	for (size_t i = 0; i < n; i++) {
		if (e[i].done == 0 && ac_load(&e[i]) != e[i].old) {
			res->mismatched++;
			for (size_t k = 0; k < n; k++) {
				if (e[k].site == e[i].site) {
					e[k].done = 3;
				}
			}
		}
	}
	/* page by page */
	for (size_t i = 0; i < n; i++) {
		if (e[i].done == 0) {
			ac_page(ops, ctx, e, n, i, 0, 1, 1, res);
		}
	}
	/* a site that is not whole: what of it was written is put back */
	for (size_t i = 0; i < n; i++) {
		int whole = 1, any = 0;

		if (e[i].done != 1) {
			continue;
		}
		for (size_t k = 0; k < n; k++) {
			if (e[k].site == e[i].site) {
				whole &= e[k].done == 1;
				any |= e[k].done == 1;
			}
		}
		if (any && !whole) {
			res->rolled_back++;
			for (size_t k = 0; k < n; k++) {
				if (e[k].site == e[i].site && e[k].done == 1) {
					e[k].done = 2;
				}
			}
		}
	}
	for (size_t i = 0; i < n; i++) {
		if (e[i].done == 2) {
			ac_page(ops, ctx, e, n, i, 2, 5, 0, res);       /* (an edit still 2 afterwards could not be put back) */
		}
	}
}

#endif /* AUDIO_CLOCK_H */
