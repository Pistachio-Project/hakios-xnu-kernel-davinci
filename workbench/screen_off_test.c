/*
 * The screen off, on a command-mode panel's display engine (drivers/board/cmdpanel.c), run as a host program with the
 * real driver. What the dark must do to the display engine: stop the autorefresh of each pingpong block that drives the
 * panel and of the INTF, and nothing else. What the lit must do: put back the values it found, pulse counts included.
 * Once each: a second dark or lit changes nothing, and dark and lit are counted once each (is_dark, the writes).
 * A tear line that never moves (a frame the display never finishes) must not hang the dark: it gives up after
 * CP_DRAIN_LIMIT_US. Not here: sleep_stats.c (its counters read the AOP's and SMEM's memory, which a host has not got)
 * and the panel's own commands, which backlight_driver_test.c runs with its DSI model.
 *
 *   screen_off_test SCENARIO     one scenario a process: the driver keeps its state in statics
 */
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#define PP_BASE         0x0ae71000u     /* the SoC's display { pingpong } (the template's): the blocks 0x800 apart */
#define PP_STRIDE       0x800u
#define INTF_BASE       0x0ae6b800u     /* the display { intf } (phone-keys): its tear block is at +0x280 */
#define PP_TEAR         0x000u
#define PP_AR           0x030u
#define INTF_TEAR_EN    0x284u
#define INTF_LINE       0x2b0u
#define INTF_AR         0x2b4u
#define AR_ON           0x80000001u     /* the loader's: every pulse */
#define HANG_MS         1000            /* a dark or lit that takes longer than this is a hang (the drain gives up at 30 ms) */

/* ---- the hardware's model ----------------------------------------------------------------------- */

static struct screen_model {
	uint32_t pp_tear[4], pp_ar[4];          /* per pingpong block: tear check, autorefresh */
	unsigned pp_ar_writes[4];
	uint32_t ib_tear, ib_ar;
	unsigned ib_ar_writes;
	uint32_t line;                          /* the INTF's line count, as read */
	bool line_moves;                        /* it counts, as a panel that takes frames does; else it stays at `line' */
	unsigned line_reads;
	unsigned errors;
	char error[160];
} m;

static void
model_error(const char *what)
{
	m.errors++;
	snprintf(m.error, sizeof(m.error), "%s", what);
	fprintf(stderr, "MODEL: %s\n", what);
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a >= PP_BASE && a < PP_BASE + 4 * PP_STRIDE) {
		unsigned n = (a - PP_BASE) / PP_STRIDE;
		uint32_t off = (a - PP_BASE) % PP_STRIDE;

		if (off == PP_TEAR) {
			return m.pp_tear[n];
		}
		if (off == PP_AR) {
			return m.pp_ar[n];
		}
	} else if (a == INTF_BASE + INTF_TEAR_EN) {
		return m.ib_tear;
	} else if (a == INTF_BASE + INTF_AR) {
		return m.ib_ar;
	} else if (a == INTF_BASE + INTF_LINE) {
		m.line_reads++;
		if (m.line_moves) {
			m.line = (m.line + 100) % 2400;
		}
		return m.line;
	}
	model_error("read of a display register the screen-off part has no business with");
	return 0;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (a >= PP_BASE && a < PP_BASE + 4 * PP_STRIDE) {
		unsigned n = (a - PP_BASE) / PP_STRIDE;

		if ((a - PP_BASE) % PP_STRIDE == PP_AR) {
			m.pp_ar[n] = v;
			m.pp_ar_writes[n]++;
			return;
		}
	} else if (a == INTF_BASE + INTF_AR) {
		m.ib_ar = v;
		m.ib_ar_writes++;
		return;
	}
	model_error("write to a display register the screen-off part has no business with");
}

/* (the model's addresses are the physical ones) */
vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size __unused)
{
	return phys;
}

/* ---- the driver, and the board it reads ----------------------------------------------------------- */

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#define STARTUP(phase, rank, fn)         /* (the boot runs hakios_cmdpanel_init from the start table: the test calls it) */
/* (its barriers are the ARM's "dsb sy": a full fence on the host, by the preprocessor; the source is as it is) */
#ifndef __aarch64__
#define __asm__ hakios_host_barrier
#define hakios_host_barrier __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define volatile(...)
#endif
#include "board/cmdpanel.c"
#ifndef __aarch64__
#undef volatile
#undef __asm__
#undef hakios_host_barrier
#endif
#undef printf                           /* (the log's printf is the test's: what main prints is not the driver's) */

/* ---- the scenarios ------------------------------------------------------------------------------ */

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* the loader's state on a phone that shows its own text: blocks 0, 1 and 3 drive the panel (3 with no autorefresh yet), 2 does not */
static void
loader_state(void)
{
	memset(&m, 0, sizeof(m));
	m.pp_tear[0] = m.pp_tear[1] = m.pp_tear[3] = 1;
	m.pp_ar[0] = 0x80000005u;               /* pulse count 5: a lit must put that back, not AR_ON */
	m.pp_ar[1] = 0x80000003u;
	m.pp_ar[2] = 0x80000009u;               /* no tear check: not the panel's, not to be touched */
	m.ib_tear = 1;
	m.ib_ar = AR_ON;
	m.line_moves = true;
}

/* the driver's boot: the boot arg, then the counts start from zero */
static void
start(const char *args)
{
	const struct hakios_board *b;
	static struct hakios_board copy;

	board = "phone-keys";
	b = hakios_board();
	if (b == NULL) {
		return;
	}
	copy = *b;
	copy.display.intf = INTF_BASE;
	copy.display.pingpong = PP_BASE;
	found = &copy;
	boot_args = args;
	hakios_cmdpanel_init();
	for (unsigned n = 0; n < 4; n++) {
		m.pp_ar_writes[n] = 0;
	}
	m.ib_ar_writes = 0;
	m.errors = 0;
}

static void
scen_dark_lit(void)
{
	loader_state();
	start("panel_autorefresh=1");
	CHECK(m.pp_ar[3] == AR_ON, "boot: the block with a tear check and no autorefresh turned on (%#x)", m.pp_ar[3]);
	CHECK(hakios_cmdpanel_dark(true), "dark: returns true (the autorefresh was stopped)");
	CHECK(hakios_cmdpanel_is_dark(), "dark: is_dark says so");
	CHECK(m.pp_ar[0] == 0 && m.pp_ar[1] == 0 && m.pp_ar[3] == 0, "dark: the driven blocks' autorefresh stopped (%#x %#x %#x)",
	    m.pp_ar[0], m.pp_ar[1], m.pp_ar[3]);
	CHECK(m.pp_ar[2] == 0x80000009u, "dark: block 2 (no tear check) not touched (%#x)", m.pp_ar[2]);
	CHECK(m.ib_ar == 0, "dark: the INTF's autorefresh stopped (%#x)", m.ib_ar);
	CHECK(m.pp_ar_writes[0] == 1 && m.pp_ar_writes[1] == 1 && m.pp_ar_writes[3] == 1 && m.pp_ar_writes[2] == 0 && m.ib_ar_writes == 1,
	    "dark: one write per stopped block (%u %u %u %u, intf %u)", m.pp_ar_writes[0], m.pp_ar_writes[1], m.pp_ar_writes[2],
	    m.pp_ar_writes[3], m.ib_ar_writes);
	CHECK(hakios_cmdpanel_dark(false), "lit: returns true");
	CHECK(!hakios_cmdpanel_is_dark(), "lit: is_dark says not");
	CHECK(m.pp_ar[0] == 0x80000005u && m.pp_ar[1] == 0x80000003u && m.pp_ar[3] == AR_ON,
	    "lit: the values found put back, pulse counts included (%#x %#x %#x)", m.pp_ar[0], m.pp_ar[1], m.pp_ar[3]);
	CHECK(m.ib_ar == AR_ON, "lit: the INTF's autorefresh back (%#x)", m.ib_ar);
	CHECK(m.pp_ar_writes[0] == 2 && m.pp_ar_writes[1] == 2 && m.pp_ar_writes[3] == 2 && m.ib_ar_writes == 2,
	    "lit: one restore per block after the one stop (%u %u %u, intf %u)", m.pp_ar_writes[0], m.pp_ar_writes[1], m.pp_ar_writes[3],
	    m.ib_ar_writes);
	CHECK(m.pp_ar[2] == 0x80000009u, "lit: block 2 still not touched (%#x)", m.pp_ar[2]);
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_dark_twice_lit_twice(void)
{
	loader_state();
	start("panel_autorefresh=1");
	CHECK(hakios_cmdpanel_dark(true), "first dark: true");
	CHECK(hakios_cmdpanel_dark(true), "second dark: still true (the screen is dark)");
	CHECK(hakios_cmdpanel_is_dark(), "second dark: is_dark still says dark");
	CHECK(m.pp_ar[0] == 0 && m.pp_ar_writes[0] == 1, "second dark: no second stop, the saved values kept (%#x, %u writes)",
	    m.pp_ar[0], m.pp_ar_writes[0]);
	CHECK(hakios_cmdpanel_dark(false), "first lit: true");
	CHECK(hakios_cmdpanel_dark(false), "second lit: true");
	CHECK(!hakios_cmdpanel_is_dark(), "second lit: is_dark says not dark");
	CHECK(m.pp_ar[0] == 0x80000005u && m.pp_ar_writes[0] == 2, "second lit: the values put back once, not again (%#x, %u writes)",
	    m.pp_ar[0], m.pp_ar_writes[0]);
	CHECK(m.ib_ar == AR_ON && m.ib_ar_writes == 2, "second lit: INTF restored once (%#x, %u writes)", m.ib_ar, m.ib_ar_writes);
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_lit_without_dark(void)
{
	loader_state();
	start("panel_autorefresh=1");
	CHECK(hakios_cmdpanel_dark(false), "lit with no dark: true");
	CHECK(!hakios_cmdpanel_is_dark(), "lit with no dark: not dark");
	CHECK(m.pp_ar[0] == 0x80000005u && m.pp_ar[1] == 0x80000003u && m.ib_ar == AR_ON, "lit with no dark: nothing written (%#x %#x %#x)",
	    m.pp_ar[0], m.pp_ar[1], m.ib_ar);
	CHECK(m.pp_ar_writes[0] == 0 && m.pp_ar_writes[1] == 0 && m.ib_ar_writes == 0, "lit with no dark: no write at all");
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_quiesced_way_back(void)
{
	loader_state();
	start("panel_autorefresh=1");
	CHECK(hakios_cmdpanel_dark_quiesced(true), "quiesced dark: true");
	CHECK(hakios_cmdpanel_is_dark(), "quiesced dark: is_dark says dark");
	CHECK(m.pp_ar[0] == 0 && m.ib_ar == 0, "quiesced dark: stopped (%#x, intf %#x)", m.pp_ar[0], m.ib_ar);
	CHECK(hakios_cmdpanel_dark(false), "locked lit after a quiesced dark: true");
	CHECK(m.pp_ar[0] == 0x80000005u && m.ib_ar == AR_ON, "locked lit after a quiesced dark: restored (%#x, intf %#x)", m.pp_ar[0], m.ib_ar);
	CHECK(hakios_cmdpanel_dark(true), "locked dark: true");
	CHECK(hakios_cmdpanel_dark_quiesced(false), "quiesced lit after a locked dark: true (the loader's way back)");
	CHECK(!hakios_cmdpanel_is_dark() && m.pp_ar[1] == 0x80000003u, "quiesced lit: not dark, block 1 restored (%#x)", m.pp_ar[1]);
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void *
dark_thread(void *done)
{
	hakios_cmdpanel_dark(true);
	__atomic_store_n((bool *)done, true, __ATOMIC_SEQ_CST);
	return NULL;
}

/* the display driver's kick has the lock (adreno.c: is_dark() read, then the autorefresh written): the dark waits for it; the
 * way back to the loader takes no lock at all (it panicked there, davinci 2026-12-13) */
static void
scen_kick_holds_lock(void)
{
	pthread_t thread;
	bool done = false;

	loader_state();
	start("panel_autorefresh=1");
	alarm(5);                               /* (a quiesced way that takes the lock waits for ever) */
	hakios_cmdpanel_lock();
	pthread_create(&thread, NULL, dark_thread, &done);
	usleep(50 * 1000);
	CHECK(!__atomic_load_n(&done, __ATOMIC_SEQ_CST) && !hakios_cmdpanel_is_dark() && m.pp_ar_writes[0] == 0,
	    "the dark went on while the kick had the lock");
	hakios_cmdpanel_unlock();
	pthread_join(thread, NULL);
	CHECK(hakios_cmdpanel_is_dark(), "not dark once the lock was free");
	hakios_cmdpanel_lock();
	CHECK(hakios_cmdpanel_dark_quiesced(false) && m.pp_ar[0] == 0x80000005u, "the quiesced way back with the lock held elsewhere");
	hakios_cmdpanel_unlock();
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_stuck_intf_no_hang(void)
{
	loader_state();
	m.line_moves = false;                   /* the INTF's line stays at 500 of 2340: the frame never finishes */
	m.line = 500;
	start("panel_autorefresh=1");
	uint64_t t0 = now_ms();
	bool ok = hakios_cmdpanel_dark(true);
	uint64_t took = now_ms() - t0;

	CHECK(ok && hakios_cmdpanel_is_dark(), "dark with a stuck INTF line: returns dark (%d)", ok);
	CHECK(took < HANG_MS, "dark with a stuck INTF line: no hang, took %llu ms", (unsigned long long)took);
	CHECK(took >= 20, "dark with a stuck INTF line: the transfer was not waited for (%llu ms)", (unsigned long long)took);
	CHECK(m.line_reads > 0, "dark with a stuck INTF line: the drain was waited on (%u reads)", m.line_reads);
	CHECK(m.ib_ar == 0, "dark with a stuck INTF line: INTF autorefresh stopped (%#x)", m.ib_ar);
	CHECK(hakios_cmdpanel_dark(false) && m.pp_ar[0] == 0x80000005u, "lit after a stuck dark: restored");
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_look_writes_nothing(void)
{
	loader_state();
	start("panel_autorefresh=-1");
	CHECK(m.pp_ar_writes[0] + m.pp_ar_writes[1] + m.pp_ar_writes[2] + m.pp_ar_writes[3] + m.ib_ar_writes == 0,
	    "a look (-1): no write at boot");
	CHECK(!hakios_cmdpanel_dark(true), "a look (-1): dark does nothing and says false");
	CHECK(!hakios_cmdpanel_is_dark() && m.pp_ar[0] == 0x80000005u && m.ib_ar == AR_ON, "a look (-1): nothing stopped");
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_no_tear_check(void)
{
	loader_state();
	m.pp_tear[0] = m.pp_tear[1] = m.pp_tear[3] = 0;
	start("panel_autorefresh=1");
	CHECK(!hakios_cmdpanel_dark(true), "no tear check anywhere: dark does nothing and says false");
	CHECK(!hakios_cmdpanel_is_dark() && m.pp_ar_writes[0] + m.pp_ar_writes[1] + m.pp_ar_writes[2] + m.pp_ar_writes[3] == 0,
	    "no tear check anywhere: nothing written");
	CHECK(m.errors == 0, "model: %s", m.error);
}

static void
scen_off_arg(void)
{
	loader_state();
	start("panel_autorefresh=0");
	CHECK(!hakios_cmdpanel_dark(true), "panel_autorefresh=0: dark does nothing and says false");
	CHECK(m.pp_ar_writes[0] + m.pp_ar_writes[1] + m.pp_ar_writes[3] + m.ib_ar_writes == 0 && m.pp_ar[3] == 0,
	    "panel_autorefresh=0: nothing written at boot or at dark");
	CHECK(m.errors == 0, "model: %s", m.error);
}

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "dark_lit", scen_dark_lit },
	{ "dark_twice_lit_twice", scen_dark_twice_lit_twice },
	{ "lit_without_dark", scen_lit_without_dark },
	{ "quiesced_way_back", scen_quiesced_way_back },
	{ "kick_holds_lock", scen_kick_holds_lock },
	{ "stuck_intf_no_hang", scen_stuck_intf_no_hang },
	{ "look_writes_nothing", scen_look_writes_nothing },
	{ "no_tear_check", scen_no_tear_check },
	{ "off_arg", scen_off_arg },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	fprintf(stderr, "unknown scenario %s\n", argv[1]);
	return 2;
}
