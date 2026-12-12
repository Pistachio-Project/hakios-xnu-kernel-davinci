/*
 * The allow-list of the kernel's own UFS driver's writes (drivers/board/ufshc.c, ufshc_write_allowed() and
 * ufshc_write_gate()), as it is: the gate is the boot-arg ufs_native_write (0 off, the default; 1 the scratch window
 * only; 2 the data window), and a write of n 4 KiB blocks at absolute LBA lba of LUN 0 may go only if it lies wholly in
 * the window the gate names. Windows (Documentation/ufs-native.md):
 *   scratch  15288315..15304698   (the last 64 MiB of darwin)
 *   data     12158976..15304698   (relative 3145728.., the scratch window is its tail)
 * Everything else -- the first block of darwin, the system volume, var_store's 2091520 and 2097152..3145727 relative
 * (absolute 11104768 and 11111424..12158975), the GPT, the blocks either side of the windows, a write that wraps past
 * 2^64, an empty write -- is refused at every gate. The scenarios are run one a process; the boot-arg is read as the
 * probe reads it and the gate opened as a GPT check that passes opens it (as_after_a_good_gpt), then asked through
 * ufshc_write_gate() and ufshc_write_allowed(), as the driver's own callers ask.
 *
 *   ufs_write_gate_test SCENARIO
 */
#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#include "board/ufshc.c"

/* the controller itself is not part of this: what would reach it stops the test */
static void __attribute__((noreturn))
not_here(const char *what)
{
	fprintf(stderr, "FAIL: %s was called: the whitelist's test reaches no controller\n", what);
	exit(1);
}
vm_offset_t ml_io_map(vm_offset_t phys_addr __unused, vm_size_t size __unused) { not_here("ml_io_map"); }
vm_offset_t ml_io_map_unmappable(vm_offset_t p __unused, vm_size_t s __unused, unsigned int f __unused) { not_here("ml_io_map_unmappable"); }
uint64_t kvtophys(vm_offset_t va __unused) { not_here("kvtophys"); }
boolean_t pmap_valid_address(uint64_t addr __unused) { not_here("pmap_valid_address"); }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { not_here("FlushPoC_DcacheRegion"); }
boolean_t ml_set_interrupts_enabled(boolean_t enable __unused) { not_here("ml_set_interrupts_enabled"); }
unsigned int cpu_broadcast_xcall(uint32_t *s __unused, boolean_t x __unused, void (*f)(void *) __unused, void *p __unused) { not_here("cpu_broadcast_xcall"); }

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define DARWIN_FIRST   9013248ull
#define DARWIN_LAST    15304698ull
#define SCRATCH_FIRST  15288315ull
#define DATA_FIRST     12158976ull
#define WRITE_LAST     15304698ull

/* what the design says, written out again here, not taken from the driver */
static bool
model(int gate, uint64_t lba, uint32_t n)
{
	uint64_t first = gate == 1 ? SCRATCH_FIRST : gate == 2 ? DATA_FIRST : 1;
	/* gate 1: to darwin's end (the scratch); gate 2: the data volume only, which stops where the scratch starts */
	uint64_t last = gate == 1 ? WRITE_LAST : gate == 2 ? SCRATCH_FIRST - 1 : 0;

	if (gate != 1 && gate != 2) {
		return false;
	}
	return n != 0 && lba >= first && lba <= last && (uint64_t)n <= last - lba + 1;
}

static void
every_place(int expected_gate)
{
	static const uint64_t places[] = {
		0, 1, 2, 33, 34, 4096, DARWIN_FIRST - 1, DARWIN_FIRST, DARWIN_FIRST + 2042368 - 1,
		DARWIN_FIRST + 2091520, DARWIN_FIRST + 2097152, DARWIN_FIRST + 3145727, DATA_FIRST - 2, DATA_FIRST - 1, DATA_FIRST,
		DATA_FIRST + 1, SCRATCH_FIRST - 2, SCRATCH_FIRST - 1, SCRATCH_FIRST, SCRATCH_FIRST + 1, 15300000, WRITE_LAST - 255,
		WRITE_LAST - 256, WRITE_LAST - 1, WRITE_LAST, WRITE_LAST + 1, WRITE_LAST + 2, 0x100000000ull, ~0ull - 255, ~0ull - 1, ~0ull,
	};
	static const uint32_t counts[] = { 0, 1, 2, 255, 256, 257, 16384, 16385, 0x7fffffffu, 0xffffffffu };
	unsigned allowed = 0;

	CHECK(ufshc_write_gate() == expected_gate, "the gate is %d: %d", expected_gate, ufshc_write_gate());
	for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		for (unsigned k = 0; k < sizeof(counts) / sizeof(counts[0]); k++) {
			bool want = model(expected_gate, places[i], counts[k]), got = ufshc_write_allowed(places[i], counts[k]);

			allowed += got;
			CHECK(got == want, "gate %d, %llu blocks at %llu: %s, should be %s", expected_gate, (unsigned long long)counts[k],
			    (unsigned long long)places[i], got ? "allowed" : "refused", want ? "allowed" : "refused");
		}
	}
	CHECK((expected_gate == 0) == (allowed == 0), "something is allowed exactly when the gate is not 0: %u", allowed);
}

/*
 * The driver reads ufs_native_write= once, in ufshc_probe, and opens the gate only once the GPT has been
 * read back through it and is what the windows were made for (hc_gpt_verify, at the first switch-in). Here:
 * the probe's reading of the boot-arg (the same lines), the gate checked to be shut before the GPT, and
 * then opened the way a GPT that passes opens it (hc_gate = hc_gate_asked).
 */
static void
as_after_a_good_gpt(const char *args)
{
	uint32_t asked = 0;

	boot_args = args;
	PE_parse_boot_argn("ufs_native_write", &asked, sizeof(asked));
	hc_gate_asked = asked == 1 ? GATE_SCRATCH : asked == 2 ? GATE_DATA : GATE_OFF;
	hc_gate = GATE_OFF;
	CHECK(ufshc_write_gate() == 0 && !ufshc_write_allowed(SCRATCH_FIRST, 1), "'%s': shut until the GPT is checked", args);
	hc_gate = hc_gate_asked;
}

/* the default: nothing is allowed anywhere */
static void gate_default(void) { as_after_a_good_gpt(""); every_place(0); }
static void gate_zero(void) { as_after_a_good_gpt("ufs_native_write=0"); every_place(0); }
static void gate_scratch(void) { as_after_a_good_gpt("ufs_native_write=1"); every_place(1); }
static void gate_data(void) { as_after_a_good_gpt("ufs_native_write=2"); every_place(2); }
/* a value that is not 0, 1 or 2 is not a gate: off, whatever it is */
static void
gate_garbage(void)
{
	static const char *const args[] = { "ufs_native_write=3", "ufs_native_write=255", "ufs_native_write=-1", "ufs_native_write=0x10",
	    "ufs_native_write=", "ufs_native_write=x", "ufs_native_writes=1", "ufs_native=1" };

	for (unsigned i = 0; i < sizeof(args) / sizeof(args[0]); i++) {
		as_after_a_good_gpt(args[i]);
		CHECK(ufshc_write_gate() == 0, "'%s' is no gate: %d", args[i], ufshc_write_gate());
		CHECK(!ufshc_write_allowed(SCRATCH_FIRST, 1), "'%s': nothing allowed", args[i]);
	}
}

/* the scratch window is inside the data window, which is inside darwin; the numbers of the design */
static void
windows_are_nested(void)
{
	CHECK(SCRATCH_FIRST >= DATA_FIRST && DATA_FIRST > DARWIN_FIRST + 3145727, "scratch inside data, data after var_store's area");
	CHECK(WRITE_LAST - SCRATCH_FIRST + 1 == 16384, "the scratch window is 16384 blocks = 64 MiB");
	CHECK(DATA_FIRST - DARWIN_FIRST == 3145728, "the data window begins at relative block 3145728");
	CHECK(SCRATCH_FIRST - DATA_FIRST == 3129339ull, "the data volume (gate 2) is 3129339 blocks, the scratch not in it");
	CHECK(DARWIN_LAST == 15304698ull, "darwin ends where the data window does");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "gate_default", gate_default }, { "gate_zero", gate_zero }, { "gate_scratch", gate_scratch }, { "gate_data", gate_data },
		{ "gate_garbage", gate_garbage }, { "windows_are_nested", windows_are_nested },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
