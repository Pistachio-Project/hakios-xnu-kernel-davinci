/*
 * The scratch writer (drivers/board/ufs_scratch.h, boot-args ufs_scratch_test=1 and ufs_scratch_verify=1), as it is, over a
 * model of the disk: 64 MiB of window plus the blocks around it and a GPT, in the test's memory. The model is also where
 * things go wrong on purpose: a write dropped, a bit flipped on the way back, a write that spills one block past its end,
 * a block of someone else's data in the window, a torn block. What is tested: a clean run writes only inside the window
 * (the model counts every block written outside it, and any is a failure), in every size from 4 KiB to 1 MiB, at queue
 * depth 1 and above; it refuses, before any write, when the window holds anything that is not zero or ours or when the
 * gate is not 1; it finds each fault above; and the verify-only mode names a torn or misplaced block and a bad GPT.
 *
 *   ufs_scratch_test SCENARIO
 */
#include "fakekernel.h"

#include "board/ufs_scratch.h"     /* (drivers/board: the kernel builds it into board/ufs.c) */

#define LOW_BLOCKS  64u                 /* the model's blocks from 0: the GPT is in them */
#define AROUND      8u                  /* blocks it holds before and after the window */

static uint8_t *low;                                    /* LBA 0..LOW_BLOCKS-1 */
static uint8_t *high;                                   /* US_FIRST-AROUND .. US_LAST+AROUND */
static unsigned failures;
static unsigned stray_blocks;                           /* blocks written outside the window */
static uint32_t sizes_seen;                             /* bit n: a write of 1<<n blocks was seen */
static unsigned drop_write_at, flip_read_at, spill;     /* faults: the Nth write dropped, the Nth read's first bit flipped, spill */
static unsigned writes_n, reads_n;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char log_text[1 << 16];

#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint8_t *
where(uint64_t lba)
{
	if (lba < LOW_BLOCKS) {
		return low + lba * US_BS;
	}
	if (lba >= US_FIRST - AROUND && lba <= US_LAST + AROUND) {
		return high + (lba - (US_FIRST - AROUND)) * US_BS;
	}
	return NULL;
}

static int
m_read(uint64_t lba, uint32_t n, void *buf)
{
	pthread_mutex_lock(&lock);
	reads_n++;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *p = where(lba + i);

		if (p == NULL) {
			pthread_mutex_unlock(&lock);
			return 5;
		}
		memcpy((uint8_t *)buf + (size_t)i * US_BS, p, US_BS);
	}
	if (flip_read_at != 0 && reads_n == flip_read_at) {
		((uint8_t *)buf)[100] ^= 1;
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static int
m_write(uint64_t lba, uint32_t n, const void *buf, bool fua)
{
	(void)fua;
	pthread_mutex_lock(&lock);
	writes_n++;
	for (unsigned b = 0; b < 31; b++) {
		if (n == (1u << b)) {
			sizes_seen |= 1u << b;
		}
	}
	if (drop_write_at != 0 && writes_n == drop_write_at) {
		pthread_mutex_unlock(&lock);
		return 0;
	}
	for (uint32_t i = 0; i < n + (spill ? 1u : 0u); i++) {
		uint8_t *p = where(lba + i);

		if (lba + i < US_FIRST || lba + i > US_LAST) {
			stray_blocks++;
		}
		if (p == NULL) {
			pthread_mutex_unlock(&lock);
			return 5;
		}
		memcpy(p, (const uint8_t *)buf + (size_t)(i < n ? i : n - 1) * US_BS, US_BS);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static int m_sync(void) { return 0; }

static bool
m_allowed(uint64_t lba, uint32_t n)
{
	return us_in_window(lba, n);
}

static void *m_alloc(size_t bytes) { return calloc(1, bytes); }
static void m_release(void *p, size_t bytes) { (void)bytes; free(p); }

struct fan { int (*fn)(unsigned, void *); void *arg; unsigned w; };

static void *
fan_run(void *p)
{
	struct fan *f = p;

	f->fn(f->w, f->arg);
	return NULL;
}

static int
m_parallel(unsigned n, int (*fn)(unsigned, void *), void *arg)
{
	pthread_t t[US_MAX_QD];
	struct fan f[US_MAX_QD];

	for (unsigned i = 0; i < n; i++) {
		f[i] = (struct fan){ fn, arg, i };
		pthread_create(&t[i], NULL, fan_run, &f[i]);
	}
	for (unsigned i = 0; i < n; i++) {
		pthread_join(t[i], NULL);
	}
	return 0;
}

static void
m_log(const char *format, ...)
{
	va_list a;
	size_t at = strlen(log_text);

	va_start(a, format);
	vsnprintf(log_text + at, sizeof(log_text) - at, format, a);
	va_end(a);
}

static struct ufs_scratch_ops ops = {
	.read = m_read, .write = m_write, .sync = m_sync, .write_allowed = m_allowed, .gate = 1, .slots = 31,
	.alloc = m_alloc, .release = m_release, .parallel = m_parallel, .log = m_log,
};

/* a GPT with good CRCs: header in block 1, 128 entries of 128 bytes in blocks 2..5 */
static void
make_gpt(void)
{
	uint8_t *h = low + US_BS, *e = low + 2 * US_BS;

	for (unsigned i = 0; i < 128 * 128; i++) {
		e[i] = (uint8_t)(i * 7 + 1);
	}
	memcpy(h, "EFI PART", 8);
	us_put32(h + 12, 92);
	us_put64(h + 72, 2);
	us_put32(h + 80, 128);
	us_put32(h + 84, 128);
	us_put32(h + 88, us_crc32(0, e, 128 * 128));
	us_put32(h + 16, 0);
	us_put32(h + 16, us_crc32(0, h, 92));
}

static void
fresh(void)
{
	us_crc_init();
	free(low);
	free(high);
	low = calloc(LOW_BLOCKS, US_BS);
	high = calloc(US_COUNT + 2 * AROUND, US_BS);
	for (unsigned i = 0; i < 4; i++) {         /* the blocks around the window hold something, not zeros */
		memset(where(US_FIRST - 1 - i), 0x30 + i, US_BS);
		memset(where(US_LAST + 1 + i), 0x40 + i, US_BS);
	}
	make_gpt();
	stray_blocks = sizes_seen = drop_write_at = flip_read_at = spill = writes_n = reads_n = 0;
	log_text[0] = 0;
	ops.gate = 1;
	ops.slots = 31;
	ops.parallel = m_parallel;
}

static bool
said(const char *s)
{
	return strstr(log_text, s) != NULL;
}

static unsigned
touched(void)
{
	unsigned n = 0;

	for (uint32_t i = 0; i < US_COUNT; i++) {
		uint8_t *p = where(US_FIRST + i);

		for (unsigned k = 0; k < US_BS; k += 8) {
			if (us_get64(p + k) != 0) {
				n++;
				break;
			}
		}
	}
	return n;
}

/* ---- scenarios ------------------------------------------------------------------------------------------------ */

/* a block that says what it is: kinds, and each way of being wrong */
static void
block_format(void)
{
	uint8_t b[US_BS];
	uint32_t g = 0;

	fresh();
	us_fill(b, 1234, 7, 1);
	CHECK(us_kind_of(b, 1234, &g) == US_OURS && g == 7, "a block of ours, generation 7");
	CHECK(us_kind_of(b, 1235, NULL) == US_MISPLACED, "for another place");
	for (unsigned at = 0; at < US_BS; at += 61) {
		uint8_t c[US_BS];

		memcpy(c, b, US_BS);
		c[at] ^= 0x10;
		CHECK(us_kind_of(c, 1234, NULL) != US_OURS, "a flipped bit at %u is found", at);
	}
	memset(b, 0, US_BS);
	CHECK(us_kind_of(b, 5, NULL) == US_ZERO, "zero");
	b[4095] = 1;
	CHECK(us_kind_of(b, 5, NULL) == US_FOREIGN, "one byte of something else");
	CHECK(us_crc32(0, "123456789", 9) == 0xcbf43926u, "CRC-32 of the standard test string");
}

/* the window's edges, sizes and overflow */
static void
window_edges(void)
{
	fresh();
	CHECK(us_in_window(US_FIRST, 1) && us_in_window(US_LAST, 1) && us_in_window(US_FIRST, 256), "inside");
	CHECK(us_in_window(US_LAST + 1 - 256, 256) && !us_in_window(US_LAST + 2 - 256, 256), "the last megabyte, and one more block");
	CHECK(!us_in_window(US_FIRST - 1, 1) && !us_in_window(US_LAST + 1, 1) && !us_in_window(US_FIRST - 1, 2), "outside by one");
	CHECK(!us_in_window(US_FIRST, 0) && !us_in_window(US_FIRST, 257), "no blocks, too many");
	CHECK(!us_in_window(~0ull, 2) && !us_in_window(~0ull - 1, 4), "no wrap past 2^64");
	CHECK(US_LAST == 15304698ull && US_COUNT == 16384, "the window the design names");
}

/* a clean run: written, in every size, at every depth, and nothing outside the window */
static void
clean_run(void)
{
	fresh();
	CHECK(ufs_scratch_write_test(&ops) == 0, "passes: %s", log_text);
	CHECK(stray_blocks == 0, "%u blocks outside the window", stray_blocks);
	for (unsigned b = 0; b <= 8; b++) {
		CHECK(sizes_seen & (1u << b), "a write of %u blocks seen", 1u << b);
	}
	CHECK(said("ufs: scratch: PASS") && said("guard=unchanged") && said("mismatches=0 errors=0"), "said so: %s", log_text);
	CHECK(said("qd2 ") && said("qd4 ") && said("qd8 ") && said("qd16 ") && said("qd31 "), "every queue depth");
	CHECK(touched() > 0, "something is in the window");
	/* the second run's generation follows the first's, and the verify mode is content */
	log_text[0] = 0;
	CHECK(ufs_scratch_write_test(&ops) == 0 && said("generation 2,"), "a second run: %s", log_text);
	CHECK(ufs_scratch_verify(&ops) == 0 && said("verify: PASS"), "verify: %s", log_text);
}

/* fewer slots than the depths: only those; no thread helper: none */
static void
queue_depths(void)
{
	fresh();
	ops.slots = 8;
	CHECK(ufs_scratch_write_test(&ops) == 0 && said("qd8 ") && !said("qd16 "), "8 slots: %s", log_text);
	fresh();
	ops.parallel = NULL;
	CHECK(ufs_scratch_write_test(&ops) == 0 && !said("qd2 ") && said("not tried"), "no threads: %s", log_text);
}

/* the gate: 0 and 2 write nothing; so does anything in the window that is not ours */
static void
refusals(void)
{
	for (int gate = 0; gate <= 3; gate++) {
		if (gate == 1) {
			continue;
		}
		fresh();
		ops.gate = gate;
		CHECK(ufs_scratch_write_test(&ops) == 1 && writes_n == 0 && said("REFUSED") && touched() == 0, "gate %d: %s", gate, log_text);
	}
	fresh();
	memset(where(US_FIRST + 5000), 0x11, 100);
	CHECK(ufs_scratch_write_test(&ops) == 1 && writes_n == 0 && said("REFUSED"), "foreign data: %s", log_text);
	fresh();
	us_fill(where(US_FIRST + 77), US_FIRST + 77, 3, 1);
	where(US_FIRST + 77)[500] ^= 1;
	CHECK(ufs_scratch_write_test(&ops) == 1 && writes_n == 0, "a torn block of ours: %s", log_text);
	fresh();
	us_fill(where(US_FIRST + 77), US_FIRST + 78, 3, 1);
	CHECK(ufs_scratch_write_test(&ops) == 1 && writes_n == 0, "a misplaced block: %s", log_text);
	fresh();
	us_fill(where(US_FIRST + 77), US_FIRST + 77, 3, 1);
	CHECK(ufs_scratch_write_test(&ops) == 0 && said("generation 4,"), "a block of ours is fine, newest 3: %s", log_text);
	fresh();
	make_gpt();
	low[US_BS + 40] ^= 1;
	CHECK(ufs_scratch_write_test(&ops) == 1 && writes_n == 0 && said("GPT is not good"), "a bad GPT: %s", log_text);
}

/* the driver's own allow-list saying no to something: not sent, an error counted */
static bool deny_all(uint64_t lba, uint32_t n) { (void)lba; (void)n; return false; }

static void
driver_refuses(void)
{
	fresh();
	ops.write_allowed = deny_all;
	CHECK(ufs_scratch_write_test(&ops) == 2 && writes_n == 0 && said("NOT sent"), "%s", log_text);
	ops.write_allowed = m_allowed;
}

/* what goes wrong on the way, found */
static void
faults(void)
{
	fresh();
	drop_write_at = 3;
	CHECK(ufs_scratch_write_test(&ops) == 2 && said("MISMATCH") && said("FAIL"), "a dropped write: %s", log_text);
	fresh();
	flip_read_at = 150;
	CHECK(ufs_scratch_write_test(&ops) == 2, "a flipped bit on a read: %s", log_text);
	fresh();
	spill = 1;
	CHECK(ufs_scratch_write_test(&ops) == 2 && said("guard=CHANGED"), "a write that spills past the window: %s", log_text);
	CHECK(stray_blocks > 0, "(the model saw the spill)");
}

/* verify-only: names what a reset leaves behind */
static void
verify_only(void)
{
	fresh();
	CHECK(ufs_scratch_verify(&ops) == 0 && writes_n == 0, "an empty window passes, nothing written: %s", log_text);
	CHECK(ufs_scratch_write_test(&ops) == 0, "run");
	where(US_FIRST + 9)[3000] ^= 0x40;
	CHECK(ufs_scratch_verify(&ops) == 2 && said("torn=1"), "a torn block: %s", log_text);
	fresh();
	CHECK(ufs_scratch_write_test(&ops) == 0, "run");
	memcpy(where(US_FIRST + 9), where(US_FIRST + 10), US_BS);
	log_text[0] = 0;
	CHECK(ufs_scratch_verify(&ops) == 2 && said("misplaced=1"), "a misplaced block: %s", log_text);
	fresh();
	memset(where(US_FIRST + 9), 0x77, US_BS);
	CHECK(ufs_scratch_verify(&ops) == 2 && said("foreign=1"), "a foreign block: %s", log_text);
	fresh();
	low[2 * US_BS + 10] ^= 1;
	CHECK(ufs_scratch_verify(&ops) == 2 && said("gpt=BAD"), "a bad GPT entry array: %s", log_text);
}

/* the boot-args: nothing asked, nothing done; test needs the gate, verify does not */
static void
boot_args_read(void)
{
	fresh();
	boot_args = "";
	CHECK(ufs_scratch_boot(&ops) == 0 && writes_n == 0 && reads_n == 0, "nothing asked, nothing touched");
	boot_args = "ufs_scratch_test=1";
	ops.gate = 0;
	CHECK(ufs_scratch_boot(&ops) == 1 && writes_n == 0, "test without the gate: %s", log_text);
	fresh();
	boot_args = "ufs_scratch_verify=1";
	ops.gate = 0;
	CHECK(ufs_scratch_boot(&ops) == 0 && writes_n == 0 && reads_n > 0, "verify without the gate reads");
	fresh();
	boot_args = "ufs_scratch_test=1 ufs_scratch_verify=1";
	CHECK(ufs_scratch_boot(&ops) == 0 && writes_n > 0 && stray_blocks == 0, "both: %s", log_text);
	CHECK(strstr(log_text, "verify: PASS") < strstr(log_text, "ufs: scratch: PASS"), "verify first");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "block_format", block_format }, { "window_edges", window_edges }, { "clean_run", clean_run },
		{ "queue_depths", queue_depths }, { "refusals", refusals }, { "driver_refuses", driver_refuses },
		{ "faults", faults }, { "verify_only", verify_only }, { "boot_args_read", boot_args_read },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
