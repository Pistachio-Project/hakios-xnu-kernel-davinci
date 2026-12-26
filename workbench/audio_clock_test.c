/*
 * The audio clock patch of audiomxd (userland/userland/src/audio_clock.h, which inject_audioclock.c's audio_clock_patch() uses), as a
 * host program: what it finds in code and constants that take the host clock for Apple's 24 MHz, what it writes for this
 * phone's 19.2 MHz counter (mach_timebase_info 625/12), and that it writes nothing it was not sure of.
 *
 * The instructions are those of iOS 27.2's CoreAudio (24B119) and AudioToolbox, at the sites the judge of logs/223150-run.log
 * found (22c4fb030, 22bf9b9b0, 22c41d6d8, 22c41d0d8, 22c4f1158, 1b2990248 ...): the words are the cache's, the expected
 * results are written out by hand and checked with a disassembler, not made by the code under test.
 *
 *   audio_clock_test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_clock.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define NEW_NUMER 625u
#define NEW_DENOM 12u

/* movz w8,#625 ... : what the sites become */
#define W625(r)   (0x52804e20u | (r))
#define W12(r)    (0x52800180u | (r))

static struct ac_edit edits[64];
static struct ac_counts counts;
static uint32_t site;

static size_t
scan(const uint32_t *code, size_t n)
{
	memset(edits, 0, sizeof(edits));
	memset(&counts, 0, sizeof(counts));
	site = 0;
	return ac_scan_code(code, n, (uintptr_t)code, NEW_NUMER, NEW_DENOM, edits, 64, &site, &counts);
}

static void
expect(size_t k, size_t at, const uint32_t *code, uint32_t old, uint32_t value, const char *what)
{
	CHECK(edits[k].addr == (uintptr_t)(code + at), "%s: edit %zu at word %zu, found %#lx", what, k, at,
	    (unsigned long)((const uint32_t *)edits[k].addr - code));
	CHECK(edits[k].old == old, "%s: edit %zu was %#llx, expected %#x", what, k, (unsigned long long)edits[k].old, old);
	CHECK(edits[k].value == value, "%s: edit %zu becomes %#llx, expected %#x", what, k, (unsigned long long)edits[k].value, value);
}

/* ticks -> ns the simple way: CoreAudio's IOWorkLoop sleep (22c4fb030) */
static void
simple_site(void)
{
	static const uint32_t code[] = {
		0xaa0103f4,             /* mov x20,x1 */
		0x52800fa8,             /* mov w8,#125 */
		0x9b087c20,             /* mul x0,x1,x8 */
		0x9bc87c21,             /* umulh x1,x1,x8 */
		0x52800062,             /* mov w2,#3 */
		0xd2800003,             /* mov x3,#0 */
		0x94eff73f,             /* bl ___udivti3 */
		0xaa0003f5,             /* mov x21,x0 */
	};
	const size_t n = scan(code, sizeof(code) / 4);

	CHECK(n == 2, "edits %zu", n);
	CHECK(counts.ticks_to_ns == 1 && counts.divides == 1 && counts.ns_to_ticks == 0 && counts.left_alone == 0, "counts");
	expect(0, 1, code, 0x52800fa8, 0x52804e28, "movz w8,#625");
	expect(1, 4, code, 0x52800062, 0x52800182, "mov w2,#12");
	CHECK(edits[0].site == edits[1].site, "one site");
	CHECK(edits[0].kind == AC_TICKS_TO_NS && edits[0].size == 4, "kind");
}

/* the product moved to x0 before the divide (22bf9b9b0): other instructions between the multiplies and the divide */
static void
moved_product(void)
{
	static const uint32_t code[] = {
		0x52800fa9,             /* mov w9,#125 */
		0x9b097c08,             /* mul x8,x0,x9 */
		0x9bc97c01,             /* umulh x1,x0,x9 */
		0xaa0803e0,             /* mov x0,x8 */
		0x52800062, 0xd2800003, 0x950574de,
		0xeb0002a1,             /* subs x1,x21,x0 */
	};
	const size_t n = scan(code, sizeof(code) / 4);

	CHECK(n == 2, "edits %zu", n);
	CHECK(counts.ticks_to_ns == 1 && counts.divides == 1, "counts");
	expect(0, 0, code, 0x52800fa9, 0x52804e29, "movz w9,#625");
	expect(1, 4, code, 0x52800062, 0x52800182, "mov w2,#12");
}

/* one movz in a callee-saved register for three divides (22c41d6d8): one site, four words */
static void
shared_register(void)
{
	static const uint32_t code[] = {
		0x52800fb9,             /* mov w25,#125 */
		0x9b197ea0, 0x9bd97ea1, 0x52800062, 0xd2800003, 0x94f36d95,    /* x21 */
		0xaa0003f3,             /* mov x19,x0 */
		0x9b197ec0, 0x9bd97ec1, 0x52800062, 0xd2800003, 0x94f36d8f,    /* x22 */
		0xaa0003f4,             /* mov x20,x0 */
		0x9b197f00, 0x9bd97f01, 0x52800062, 0xd2800003, 0x94f36d89,    /* x24 */
		0xaa0003f8,             /* mov x24,x0 */
		0xd65f03c0,             /* ret (a callee-saved register is followed to its end: see callee_saved()) */
	};
	const size_t n = scan(code, sizeof(code) / 4);

	CHECK(n == 4, "edits %zu", n);
	CHECK(counts.ticks_to_ns == 1 && counts.divides == 3 && counts.left_alone == 0, "counts %u %u %u", counts.ticks_to_ns,
	    counts.divides, counts.left_alone);
	expect(0, 0, code, 0x52800fb9, 0x52804e39, "movz w25,#625");
	expect(1, 3, code, 0x52800062, 0x52800182, "first divide");
	expect(2, 9, code, 0x52800062, 0x52800182, "second divide");
	CHECK(n == 4 && edits[3].addr == (uintptr_t)(code + 15) && edits[3].value == 0x52800182, "third divide");
	CHECK(n == 4 && edits[0].site == edits[3].site, "all in one site");
}

/* ns -> ticks: the 3 becomes 12, the add that made x*3 becomes a mul, the 125 becomes 625 (22c41d0d8, 22c4f1158) */
static void
reverse_sites(void)
{
	static const uint32_t code[] = {
		0x52800069,             /* mov w9,#3 */
		0x9bc97d01,             /* umulh x1,x8,x9 */
		0x8b080500,             /* add x0,x8,x8,lsl #1 */
		0x52800fa2,             /* mov w2,#125 */
		0xd2800003,             /* mov x3,#0 */
		0x94f36f15,             /* bl ___udivti3 */
		0xd503201f,             /* nop */
		0x52800068,             /* mov w8,#3 */
		0x9bc87c01,             /* umulh x1,x0,x8 */
		0x8b000400,             /* add x0,x0,x0,lsl #1 */
		0x52800fa2, 0xd2800003, 0x94f01ef5,
	};
	const size_t n = scan(code, sizeof(code) / 4);

	CHECK(n == 6, "edits %zu", n);
	CHECK(counts.ns_to_ticks == 2 && counts.ticks_to_ns == 0, "counts");
	expect(0, 0, code, 0x52800069, 0x52800189, "mov w9,#12");
	expect(1, 2, code, 0x8b080500, 0x9b097d00, "mul x0,x8,x9");
	expect(2, 3, code, 0x52800fa2, 0x52804e22, "mov w2,#625");
	expect(3, 7, code, 0x52800068, 0x52800188, "mov w8,#12");
	expect(4, 9, code, 0x8b000400, 0x9b087c00, "mul x0,x0,x8");
	expect(5, 10, code, 0x52800fa2, 0x52804e22, "mov w2,#625");
	CHECK(edits[0].site == edits[2].site && edits[0].site != edits[3].site, "sites");

	/* the add before the umulh is the same site */
	static const uint32_t swapped[] = { 0x52800069, 0x8b080500, 0x9bc97d01, 0x52800fa2, 0xd2800003, 0x94f36f15 };

	CHECK(scan(swapped, 6) == 3, "swapped order");
	expect(1, 1, swapped, 0x8b080500, 0x9b097d00, "mul at the add's place");
}

/* what looks alike and is not: nothing is written */
static void
look_alikes(void)
{
	/* 125 stored in a structure (CoreAudio's logging, 22bfb2dc0): no multiply, no divide */
	static const uint32_t logging[] = { 0x52808008, 0x79001be8, 0x52800faa, 0xb800e3ea, 0x790027e8, 0xb90017e9, 0xd65f03c0 };
	/* 125 | 0x2104 << 16 (a log code, 22c3b1e18) */
	static const uint32_t log_code[] = { 0x52800fb8, 0x72a42098, 0x528e8ca8, 0xd65f03c0 };
	/* a multiply by it and no divide by 3 */
	static const uint32_t no_divide[] = { 0x52800fa9, 0x9b097c08, 0x9bc97c01, 0x52800042, 0xd2800003, 0x94000010, 0xd65f03c0 };
	/* a divide by 3 with no 125: a 128-bit divide of something else */
	static const uint32_t other_divide[] = { 0xaa1303e0, 0x52800062, 0xd2800003, 0x94000010, 0xd65f03c0 };
	/* the multiplies without the high half */
	static const uint32_t only_mul[] = { 0x52800fa9, 0x9b097c08, 0x52800062, 0xd2800003, 0x94000010, 0xd65f03c0 };
	/* the divide without the zero in x3 */
	static const uint32_t no_x3[] = { 0x52800fa9, 0x9b097c08, 0x9bc97c01, 0x52800062, 0xd2800004, 0x94000010, 0xd65f03c0 };
	/* the divide not a call */
	static const uint32_t no_bl[] = { 0x52800fa9, 0x9b097c08, 0x9bc97c01, 0x52800062, 0xd2800003, 0xd503201f, 0xd65f03c0 };
	/* the register is x2 or x3: the divide's own */
	static const uint32_t in_x2[] = { 0x52800fa2, 0x9b027c08, 0x9bc27c01, 0x52800062, 0xd2800003, 0x94000010 };
	/* a branch before the divide */
	static const uint32_t branch[] = { 0x52800fa9, 0x9b097c08, 0x9bc97c01, 0x54000040, 0x52800062, 0xd2800003, 0x94000010 };
	/* far past the window: 24 instructions of something else between */
	uint32_t far[64];
	/* ns -> ticks with a different dividend (not x*3 by an add) or a different multiplier */
	static const uint32_t rev_no[] = { 0x52800069, 0x9bc97d01, 0x8b090500, 0x52800fa2, 0xd2800003, 0x94f36f15 };
	static const uint32_t rev_other[] = { 0x52800149, 0x9bc97d01, 0x8b080500, 0x52800fa2, 0xd2800003, 0x94f36f15 };
	static const struct { const uint32_t *code; size_t n; const char *what; } cases[] = {
		{ logging, sizeof(logging) / 4, "logging" },
		{ log_code, sizeof(log_code) / 4, "log code" },
		{ no_divide, sizeof(no_divide) / 4, "no divide by 3" },
		{ other_divide, sizeof(other_divide) / 4, "divide by 3 alone" },
		{ only_mul, sizeof(only_mul) / 4, "mul without umulh" },
		{ no_x3, sizeof(no_x3) / 4, "no zero in x3" },
		{ no_bl, sizeof(no_bl) / 4, "no call" },
		{ in_x2, sizeof(in_x2) / 4, "register x2" },
		{ branch, sizeof(branch) / 4, "branch between" },
		{ rev_no, sizeof(rev_no) / 4, "add of another register" },
		{ rev_other, sizeof(rev_other) / 4, "multiplier 10" },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const size_t n = scan(cases[i].code, cases[i].n);

		CHECK(n == 0 && counts.ticks_to_ns == 0 && counts.ns_to_ticks == 0, "%s: %zu edits", cases[i].what, n);
	}
	for (unsigned i = 0; i < 64; i++) {
		far[i] = 0xd503201f;
	}
	far[0] = 0x52800fb9;
	far[1] = 0x9b197ea0;
	far[2] = 0x9bd97ea1;
	for (unsigned i = 0; i < 3; i++) {
		far[30 + i] = (uint32_t[]){ 0x52800062, 0xd2800003, 0x94000010 }[i];
	}
	CHECK(scan(far, 64) == 0, "divide out of the window");
}

/* a second use of the register that holds 125 leaves the site alone (counted when the multiplies and a divide were seen) */
static void
other_use(void)
{
	static const uint32_t compare[] = {
		0x52800fb9, 0x9b197ea0, 0x9bd97ea1, 0x52800062, 0xd2800003, 0x94f36d95,
		0xeb1902df,             /* cmp x22,x25 */
		0xd65f03c0,
	};
	static const uint32_t stored[] = {
		0x52800fb9, 0xb9000bf9, /* str w25,[sp,#8] */
		0x9b197ea0, 0x9bd97ea1, 0x52800062, 0xd2800003, 0x94f36d95, 0xd65f03c0,
	};
	static const uint32_t after_call[] = {      /* the call took x9 with it: the next use is another value's */
		0x52800fa9, 0x9b097c08, 0x9bc97c01, 0x52800062, 0xd2800003, 0x94000010, 0xeb09011f, 0xd65f03c0,
	};
	static const uint32_t overwritten[] = {     /* x25 loaded again: nothing after it is of this site */
		0x52800fb9, 0x9b197ea0, 0x9bd97ea1, 0x52800062, 0xd2800003, 0x94f36d95,
		0xf9400bf9,             /* ldr x25,[sp,#16] */
		0xeb1902df, 0xd65f03c0,
	};

	CHECK(scan(compare, sizeof(compare) / 4) == 0 && counts.left_alone == 1, "a compare with it: %u", counts.left_alone);
	CHECK(scan(stored, sizeof(stored) / 4) == 0, "a store of it before the multiplies");
	CHECK(scan(after_call, sizeof(after_call) / 4) == 2 && counts.ticks_to_ns == 1, "caller-saved register after the call");
	CHECK(scan(overwritten, sizeof(overwritten) / 4) == 2 && counts.ticks_to_ns == 1, "overwritten register");
}

/*
 * A callee-saved register that holds 125 goes on past a conditional branch to its divide, and is followed to its end (an
 * epilogue's ldp, or a return): CADeprecated::Task::Run (AudioToolbox 1b29531c0-1b29532a0, the whole of it from the movz),
 * whose "now" is compared with Task::WakeUpAt's deadline, which is a site of its own. A read of it after the window, or no end
 * in sight, leaves the site alone; a return or a jump (retab, braa) ends a search as ret and br do.
 */
static void
callee_saved(void)
{
	static const uint32_t task_run[] = {
		0x52800fb7, 0xf90003f4, 0xf9404a70, 0xdac11ad0, 0xf8410e08, 0xaa1403e0,
		0xf2fdff70, 0xd73f0910, 0xaa0003f5, 0x390023e0, 0x39446268, 0x7100051f,
		0x540002a1, 0x955fb87f, 0x9b177c08, 0x9bd77c01, 0xaa0803e0, 0x52800062,
		0xd2800003, 0x955ff511, 0xf9409668, 0xeb00011f, 0x54000168, 0xaa0003e1,
		0x3904627f, 0xf9400270, 0xaa1303f1, 0xf2f233d1, 0xdac11a30, 0xf8428e08,
		0xaa1303e0, 0xf2e48170, 0xd73f0910, 0x39446268, 0x7100051f, 0x540000a1,
		0xf9409661, 0xaa1403e0, 0x97ffb48e, 0x14000003, 0xaa1403e0, 0x97ffb3a4,
		0x340000f5, 0xf9400290, 0xdac11ad0, 0xf8418e08, 0xaa1403e0, 0xf2eb72b0,
		0xd73f0910, 0x39422268, 0x3607f9e8, 0xa9447bfd, 0xa9434ff4, 0xa94257f6,
		0xa9415ff8, 0x910143ff, 0xd65f0fff,
	};
	uint32_t code[sizeof(task_run) / 4];
	size_t n = scan(task_run, sizeof(task_run) / 4);

	CHECK(n == 2 && counts.ticks_to_ns == 1 && counts.divides == 1 && counts.left_alone == 0, "Task::Run: %zu edits, %u %u %u", n,
	    counts.ticks_to_ns, counts.divides, counts.left_alone);
	expect(0, 0, task_run, 0x52800fb7, W625(23), "movz w23,#625");
	expect(1, 17, task_run, 0x52800062, W12(2), "mov w2,#12");

	/* cmp x8,x23 after the window (in place of cmp x8,x0 at 1b2953214): left alone */
	memcpy(code, task_run, sizeof(code));
	code[21] = 0xeb17011f;
	CHECK(scan(code, sizeof(code) / 4) == 0 && counts.left_alone == 1, "a read after the window: %u", counts.left_alone);

	/* cbz x23 before the divide: a read, which ends the search before it found a divide */
	memcpy(code, task_run, sizeof(code));
	code[12] = 0xb40002b7;
	CHECK(scan(code, sizeof(code) / 4) == 0 && counts.ticks_to_ns == 0, "cbz of it");

	/* no end in sight (the code stops before x23 is loaded again): left alone */
	CHECK(scan(task_run, 40) == 0 && counts.left_alone == 1, "not followed to its end: %u", counts.left_alone);

	/* the same with x9 (caller-saved): the b.ne still ends the search */
	memcpy(code, task_run, sizeof(code));
	code[0] = 0x52800fa9;
	code[14] = 0x9b097c08;
	code[15] = 0x9bc97c01;
	CHECK(scan(code, sizeof(code) / 4) == 0 && counts.ticks_to_ns == 0, "caller-saved past a branch");

	/* retab and braa end a search (arm64e's ret and br) */
	{
		static const uint32_t after_retab[] = { 0x52800fa9, 0xd65f0fff, 0x9b097c08, 0x9bc97c01, 0x52800062, 0xd2800003, 0x94000010 };
		static const uint32_t after_braa[] = { 0x52800fa9, 0xd71f0a10, 0x9b097c08, 0x9bc97c01, 0x52800062, 0xd2800003, 0x94000010 };

		CHECK(scan(after_retab, 7) == 0, "past a retab");
		CHECK(scan(after_braa, 7) == 0, "past a braa");
	}
}

static uint64_t
bits(double d)
{
	uint64_t v;

	memcpy(&v, &d, 8);
	return v;
}

static void
doubles(void)
{
	uint64_t section[10];
	uint8_t raw[8 * 10 + 8];
	const size_t n = sizeof(section);

	section[0] = bits(24000000.0);
	section[1] = bits(3072000.0);
	section[2] = bits(1.0 / 24000000.0);
	section[3] = bits(24000.0);              /* a sample rate as well: left alone */
	section[4] = bits(544.2176870748299);
	section[5] = bits(24000000.0);           /* a second one */
	section[6] = bits(44100.0);
	section[7] = 0x1234567890abcdefull;
	section[8] = bits(24.0);
	section[9] = bits(125.0 / 3);
	memset(edits, 0, sizeof(edits));
	memset(&counts, 0, sizeof(counts));
	site = 0;
	{
		const size_t used = ac_scan_doubles((const uint8_t *)section, n, (uintptr_t)section, NEW_NUMER, NEW_DENOM, edits, 64, &site,
		    &counts);

		CHECK(used == 4, "%zu edits", used);
		CHECK(counts.doubles[0] == 2 && counts.doubles[1] == 1 && counts.doubles[2] == 1, "counts %u %u %u", counts.doubles[0],
		    counts.doubles[1], counts.doubles[2]);
		/* 19.2 MHz, its inverse and 19.2 MHz at 44.1 kHz, as the cache's literals are the 24 MHz ones; the bit patterns written
		 * out: 19200000.0, 5.208333333333333e-08, 435.3741496598639 */
		CHECK(edits[0].addr == (uintptr_t)&section[0] && edits[0].old == bits(24000000.0) && edits[0].value == 0x41724f8000000000ull,
		    "24e6: %#llx", (unsigned long long)edits[0].value);
		CHECK(edits[1].addr == (uintptr_t)&section[2] && edits[1].value == 0x3e6bf647612f3696ull, "1/24e6: %#llx",
		    (unsigned long long)edits[1].value);
		CHECK(edits[2].addr == (uintptr_t)&section[4] && edits[2].value == 0x407b35fc845a8ecdull, "per frame: %#llx",
		    (unsigned long long)edits[2].value);
		CHECK(edits[3].addr == (uintptr_t)&section[5] && edits[3].value == 0x41724f8000000000ull, "second 24e6");
		CHECK(edits[0].value == bits(19200000.0) && edits[1].value == bits(1.0 / 19200000.0) && edits[2].value == bits(435.3741496598639),
		    "as doubles");
		CHECK(edits[0].size == 8 && edits[0].kind == AC_DOUBLE, "size and kind");
	}
	/* a section at an address that is not a multiple of 8: only the 8-aligned places are looked at */
	memset(raw, 0, sizeof(raw));
	{
		const uint64_t v = bits(24000000.0);

		memcpy(raw + 3, &v, 8);                 /* at an odd offset of the buffer: not aligned if the base is aligned */
		memset(edits, 0, sizeof(edits));
		memset(&counts, 0, sizeof(counts));
		site = 0;
		CHECK(ac_scan_doubles(raw, sizeof(raw), 0x1000, NEW_NUMER, NEW_DENOM, edits, 64, &site, &counts) == 0, "unaligned double");
		CHECK(ac_scan_doubles(raw, sizeof(raw), 0x1005, NEW_NUMER, NEW_DENOM, edits, 64, &site, &counts) == 1,
		    "base 0x1005: the double at offset 3 is at 0x1008");
	}
}

/* a Mach-O image in memory: __TEXT with code, constants and stubs, and other segments that are not looked at */
static void
sections_of_an_image(void)
{
	struct {
		struct ac_mach_header header;
		struct ac_segment text;
		struct ac_section_hdr s[6];
		struct ac_segment data;
		struct ac_section_hdr d[1];
	} *image = aligned_alloc(16384, 65536);
	struct ac_section found[8];
	uint32_t prot = 0;
	uint64_t text_vm = 0x22bf99000ull;

	memset(image, 0, 65536);
	image->header.magic = 0xfeedfacfu;
	image->header.ncmds = 2;
	image->text.cmd = 0x19;
	image->text.cmdsize = sizeof(image->text) + sizeof(image->s);
	strcpy(image->text.segname, "__TEXT");
	image->text.vmaddr = text_vm;
	image->text.vmsize = 0x4000;
	image->text.nsects = 6;
	image->text.initprot = 5;
#define SEC(i, name, seg, off, len, fl) do { strcpy(image->s[i].sectname, name); strcpy(image->s[i].segname, seg); \
	image->s[i].addr = text_vm + (off); image->s[i].size = (len); image->s[i].flags = (fl); } while (0)
	SEC(0, "__text", "__TEXT", 0x1000, 0x400, 0x80000400u);
	SEC(1, "__realtime", "__TEXT", 0x1400, 0x100, 0x80000400u);
	SEC(2, "__auth_stubs", "__TEXT", 0x1500, 0x40, 0x80000408u);   /* stubs: not code to look in */
	SEC(3, "__const", "__TEXT", 0x2000, 0x200, 0);
	SEC(4, "__cstring", "__TEXT", 0x2200, 0x100, 2);
	SEC(5, "__const", "__TEXT", 0x3fff0, 0x100, 0);                /* outside the segment: ignored */
	image->data.cmd = 0x19;
	image->data.cmdsize = sizeof(image->data) + sizeof(image->d);
	strcpy(image->data.segname, "__DATA_CONST");
	image->data.vmaddr = text_vm + 0x4000;
	image->data.nsects = 1;
	strcpy(image->d[0].sectname, "__const");
	strcpy(image->d[0].segname, "__DATA_CONST");
	image->d[0].addr = text_vm + 0x4000;
	image->d[0].size = 0x100;
	{
		const size_t n = ac_sections(image, found, 8, &prot);

		CHECK(n == 3, "%zu sections", n);
		CHECK(prot == 5, "__TEXT protection %u", prot);
		CHECK(n == 3 && found[0].code && found[0].p == (const uint8_t *)image + 0x1000 && found[0].n == 0x400, "__text");
		CHECK(n == 3 && found[1].code && found[1].p == (const uint8_t *)image + 0x1400, "__realtime");
		CHECK(n == 3 && !found[2].code && found[2].p == (const uint8_t *)image + 0x2000 && found[2].n == 0x200, "__const");
	}
	image->header.magic = 0xfeedfaceu;
	CHECK(ac_sections(image, found, 8, &prot) == 0, "a 32-bit header");
	free(image);
}

/* writing: pages of 64 bytes in a buffer, with an opener that can fail */
static struct {
	uint8_t *memory;
	uintptr_t fail_page;            /* open() of this page fails */
	unsigned opened, closed, open_now;
	int executable_while_open;      /* never */
} mock;

static int
mock_open(void *ctx, uintptr_t page)
{
	(void)ctx;
	if (page == mock.fail_page) {
		return -1;
	}
	CHECK(mock.open_now == 0, "two pages open at once");
	mock.open_now++;
	mock.opened++;
	return 0;
}

static int
mock_close(void *ctx, uintptr_t page)
{
	(void)ctx;
	(void)page;
	CHECK(mock.open_now == 1, "close of a page that is not open");
	mock.open_now--;
	mock.closed++;
	return 0;
}

static void
writing(void)
{
	static uint32_t memory[96] __attribute__((aligned(256)));      /* 4 pages of 64 bytes = 16 words */
	const struct ac_ops ops = { 64, mock_open, mock_close };
	struct ac_edit e[6];
	struct ac_result res;
	uint32_t original[96];

	for (unsigned i = 0; i < 96; i++) {
		memory[i] = 0x11110000u + i;
	}
	memcpy(original, memory, sizeof(memory));
	memset(e, 0, sizeof(e));
	/* site 0: words 1, 4 (page 0); site 1: words 15 and 16 (pages 0 and 1: across a page); site 2: word 40 (page 2), a double at 48 (page 3) */
	for (unsigned i = 0; i < 6; i++) {
		static const unsigned word[6] = { 1, 4, 15, 16, 40, 48 };
		static const unsigned owner[6] = { 0, 0, 1, 1, 2, 2 };

		e[i].addr = (uintptr_t)&memory[word[i]];
		e[i].size = 4;
		e[i].old = memory[word[i]];
		e[i].value = 0xabcd0000u + i;
		e[i].site = owner[i];
	}
	memset(&mock, 0, sizeof(mock));
	memset(&res, 0, sizeof(res));
	ac_apply(&ops, NULL, e, 6, &res);
	CHECK(res.open_failed == 0 && res.mismatched == 0 && res.rolled_back == 0 && res.close_failed == 0, "all good");
	CHECK(mock.opened == mock.closed && mock.opened == 4 && res.pages == 4, "%u pages opened", mock.opened);
	CHECK(memory[1] == 0xabcd0000u && memory[4] == 0xabcd0001u && memory[15] == 0xabcd0002u && memory[16] == 0xabcd0003u &&
	    memory[40] == 0xabcd0004u && memory[48] == 0xabcd0005u, "written");
	CHECK(memory[2] == original[2] && memory[17] == original[17] && memory[39] == original[39], "the rest untouched");

	/* a word that is not what it was: its whole site is left alone, the others are written */
	memcpy(memory, original, sizeof(memory));
	for (unsigned i = 0; i < 6; i++) {
		e[i].done = 0;
	}
	memory[4] ^= 1;
	memset(&mock, 0, sizeof(mock));
	memset(&res, 0, sizeof(res));
	ac_apply(&ops, NULL, e, 6, &res);
	CHECK(res.mismatched == 1, "mismatched sites %u", res.mismatched);
	CHECK(memory[1] == original[1] && memory[4] == (original[4] ^ 1), "site 0 left alone, as it was");
	CHECK(memory[15] == 0xabcd0002u && memory[16] == 0xabcd0003u && memory[40] == 0xabcd0004u, "the other sites written");

	/* a page that cannot be opened: the site that has a word on it is not written, and one begun is put back */
	memcpy(memory, original, sizeof(memory));
	for (unsigned i = 0; i < 6; i++) {
		e[i].done = 0;
	}
	memset(&mock, 0, sizeof(mock));
	mock.fail_page = (uintptr_t)&memory[16] & ~(uintptr_t)63;      /* the second half of site 1 */
	memset(&res, 0, sizeof(res));
	ac_apply(&ops, NULL, e, 6, &res);
	CHECK(res.open_failed == 1 && res.rolled_back == 1, "open_failed %u rolled_back %u", res.open_failed, res.rolled_back);
	CHECK(memory[15] == original[15] && memory[16] == original[16], "site 1 not written");
	CHECK(memory[1] == 0xabcd0000u && memory[4] == 0xabcd0001u && memory[40] == 0xabcd0004u && memory[48] == 0xabcd0005u,
	    "the others are");
	CHECK(mock.open_now == 0 && mock.opened == mock.closed, "every opened page closed");
}

int
main(void)
{
	simple_site();
	moved_product();
	shared_register();
	reverse_sites();
	look_alikes();
	other_use();
	callee_saved();
	doubles();
	sections_of_an_image();
	writing();
	if (failures == 0) {
		printf("audio_clock_test: ok\n");
	}
	return failures != 0;
}
