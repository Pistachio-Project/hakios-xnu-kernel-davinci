/*
 * The loader's choice of the kernel's memory (arch/arm64/boot/src/window.c), compiled as it is into a host
 * program and given memory maps a firmware might report. The kernel gets one block of RAM, the
 * largest free one, clear of the payload that sits in memory the firmware calls free; the loader
 * claims it from the firmware, which stays resident. A phone with another memory map is the first
 * thing a port meets: this is where its map can be tried.
 *
 *   loader_window_test SCENARIO      one scenario a process: the window is chosen once
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "efi.h"

#define memset loader_memset
#define memcpy loader_memcpy
#define memcmp loader_memcmp
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static char said[8192];
static void
print(const char *format, ...)
{
	snprintf(said + strlen(said), sizeof(said) - strlen(said), "%s", format);
}

#include "src/conventions.h"
#include "src/xnu.h"
#include "src/base.c"
#include "src/payload.c"
#include "src/window.c"

#undef memset
#undef memcpy
#undef memcmp

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define MB              (1ULL << 20)
#define GB              (1ULL << 30)

/* ---- a firmware -------------------------------------------------------------------------------- */

static struct { uint32_t type; uint64_t from, to; } ranges[16];
static unsigned range_count, descriptor_size = sizeof(efi_memory_descriptor);
static unsigned maps_asked;
static efi_status map_status, claim_status, low_status;
static struct { int how, kind; uint64_t pages, at; } claims[4];
static unsigned claim_count;

static void
range(uint32_t type, uint64_t from, uint64_t to)
{
	ranges[range_count].type = type;
	ranges[range_count].from = from;
	ranges[range_count++].to = to;
}

static efi_status EFIAPI
get_memory_map(uint64_t *size, void *map, uint64_t *key, uint64_t *desc_size, uint32_t *desc_ver)
{
	maps_asked++;
	if (EFI_ERROR(map_status)) {
		return map_status;
	}
	if (*size < range_count * descriptor_size) {
		return EFI_BUFFER_TOO_SMALL;
	}
	memset(map, 0xff, range_count * descriptor_size);      /* (what a larger descriptor has after the fields known) */
	for (unsigned i = 0; i < range_count; i++) {
		efi_memory_descriptor d = { .type = ranges[i].type, .phys_start = ranges[i].from, .pages = (ranges[i].to - ranges[i].from) >> 12 };

		memcpy((uint8_t *)map + i * descriptor_size, &d, sizeof(d));
	}
	*size = range_count * descriptor_size;
	*desc_size = descriptor_size;
	*desc_ver = 1;
	*key = 7;
	return 0;
}

static efi_status EFIAPI
allocate_pages(int how, int kind, uint64_t pages, uint64_t *at)
{
	if (claim_count < 4) {
		claims[claim_count].how = how;
		claims[claim_count].kind = kind;
		claims[claim_count].pages = pages;
		claims[claim_count].at = *at;
	}
	claim_count++;
	if (how == AllocateMaxAddress) {
		if (!EFI_ERROR(low_status)) {
			*at = 0x90000000ULL;            /* somewhere under the limit it gave */
		}
		return low_status;
	}
	return claim_status;            /* (also for a claim of nothing: firmwares differ) */
}

static efi_boot_services services = { .get_memory_map = get_memory_map, .allocate_pages = allocate_pages };
static struct payload_info payload;

static int
choose(void)
{
	BS = &services;
	return choose_window(&payload);
}

/* what holds for every window that is chosen: whole blocks of 32 MB in one free range, clear of the payload, claimed as it is */
static void
sound(void)
{
	bool inside = false;

	CHECK(win_size != 0 && (win_base & (BASE_ALIGN - 1)) == 0 && (win_size & (BASE_ALIGN - 1)) == 0, "the window %#llx + %#llx is whole blocks of 32 MB",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(win_size <= MAX_MEM_SIZE, "no more than the kernel's first page tables cover: %#llx", (unsigned long long)win_size);
	CHECK(win_base + win_size <= PAYLOAD_BASE || win_base >= PAYLOAD_BASE + PAYLOAD_MAX_SIZE, "the window is clear of the payload");
	for (unsigned i = 0; i < range_count; i++) {
		inside |= ranges[i].type == EfiConventionalMemory && win_base >= ranges[i].from && win_base + win_size <= ranges[i].to;
	}
	CHECK(inside || payload.forced_base != 0, "the window lies in one range the firmware calls free");
	CHECK(claims[0].how == AllocateAddress && claims[0].kind == EfiLoaderData && claims[0].at == win_base && claims[0].pages == win_size >> 12,
	    "the firmware was asked for exactly the window: %#llx, %llu pages", (unsigned long long)claims[0].at, (unsigned long long)claims[0].pages);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* a phone of 8 GB: the payload lies in the largest free range, nearer its start -- the window is what follows it */
static void
phone_8gb(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0x9fe00000ULL);
	range(0, 0x9fe00000ULL, 0xc0000000ULL);                 /* the firmware's own, the other processors' */
	range(EfiConventionalMemory, 0xc0000000ULL, 0x27fe00000ULL);
	range(4, 0x27fe00000ULL, 0x280000000ULL);               /* boot services' data at the top */
	CHECK(choose() == 1, "a window is found");
	CHECK(win_base == 0xf4000000ULL && win_size == 0x27e000000ULL - 0xf4000000ULL, "from the payload's end to the last whole 32 MB: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
	CHECK(claim_count == 2 && claims[1].how == AllocateMaxAddress && claims[1].at == 0xffffffffULL && claims[1].pages == LOW_DMA_SIZE >> 12,
	    "memory under 4 GB is asked for as well, once");
	CHECK(low_dma == 0x90000000ULL, "and kept: %#llx", (unsigned long long)low_dma);
	/* asked again (the next run of a kernel): the same window, the firmware is not asked */
	CHECK(choose() == 1 && maps_asked == 1 && claim_count == 2, "the window is chosen once");
}

/* the payload nearer the range's end: the window is what precedes it */
static void
payload_near_the_end(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0xf8000000ULL);
	CHECK(choose() == 1 && win_base == 0x80000000ULL && win_size == 0x70000000ULL, "up to the payload: %#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* a free range that ends where the payload begins is not in it: taken whole */
static void
up_to_the_payload(void)
{
	range(EfiConventionalMemory, 0xc0000000ULL, PAYLOAD_BASE);
	CHECK(choose() == 1 && win_base == 0xc0000000ULL && win_size == PAYLOAD_BASE - 0xc0000000ULL, "%#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
}

/* the payload in the middle of a range, as much before it as after: the window is what follows it */
static void
payload_in_the_middle(void)
{
	range(EfiConventionalMemory, PAYLOAD_BASE - 0x10000000ULL, PAYLOAD_BASE + PAYLOAD_MAX_SIZE + 0x10000000ULL);
	CHECK(choose() == 1 && win_base == PAYLOAD_BASE + PAYLOAD_MAX_SIZE && win_size == 0x10000000ULL, "after it: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
}

/* a free block that ends inside the payload's place: what is below it kept, not the whole block dropped */
static void
ends_in_the_payload(void)
{
	range(EfiConventionalMemory, PAYLOAD_BASE - 0x8000000ULL, PAYLOAD_BASE + 0x1000000ULL);
	CHECK(choose() == 1 && win_base == PAYLOAD_BASE - 0x8000000ULL && win_size == 0x8000000ULL, "below it: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
}

/* how many times `text' is in what was said */
static unsigned
said_times(const char *text)
{
	unsigned n = 0;

	for (const char *at = said; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

/* the memory map said: each range of 1 MB or more (not one less), and a total for each type there is of the sixteen */
static void
memory_map_said(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0x80100000ULL);    /* 256 pages: said */
	range(0, 0x80100000ULL, 0x801ff000ULL);                         /* 255: not */
	range(16, 0x80200000ULL, 0x80400000ULL);                        /* a type past the sixteen: said, in no total */
	BS = &services;
	print_memory_map();
	CHECK(said_times("  %x - %x  type") == 2, "two ranges said: %u", said_times("  %x - %x  type"));
	CHECK(said_times("  total of type") == 2, "two totals, of types 0 and 7: %u", said_times("  total of type"));
}

/* a free range the payload is not in is taken whole; ends that are not on 32 MB are cut to it */
static void
ends_are_cut(void)
{
	range(EfiConventionalMemory, 0x100001000ULL, 0x17ffff000ULL);
	range(EfiConventionalMemory, 0x40000000ULL, 0x48000000ULL);
	CHECK(choose() == 1 && win_base == 0x102000000ULL && win_size == 0x17e000000ULL - 0x102000000ULL, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* more RAM than the kernel's first page tables cover: the window is that much, from the range's start */
static void
more_than_the_kernel_takes(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x400000000ULL);  /* 12 GB */
	CHECK(choose() == 1 && win_base == 0x100000000ULL && win_size == MAX_MEM_SIZE, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* the largest of several, whatever their order; memory that is not free does not count however large */
static void
largest_free_range(void)
{
	range(EfiConventionalMemory, 0x40000000ULL, 0x60000000ULL);
	range(3, 0x100000000ULL, 0x300000000ULL);               /* boot services' code: not free */
	range(EfiConventionalMemory, 0x300000000ULL, 0x340000000ULL);
	range(EfiConventionalMemory, 0x60000000ULL, 0x70000000ULL);
	CHECK(choose() == 1 && win_base == 0x300000000ULL && win_size == 1 * GB, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* a firmware whose descriptors are longer than the fields known here (they are: the map says how long) */
static void
longer_descriptors(void)
{
	descriptor_size = sizeof(efi_memory_descriptor) + 8;
	range(EfiConventionalMemory, 0x40000000ULL, 0x60000000ULL);
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	range(EfiConventionalMemory, 0x60000000ULL, 0x70000000ULL);
	CHECK(choose() == 1 && win_base == 0x100000000ULL && win_size == 2 * GB, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* no free range of 32 MB anywhere: no window, and the kernel is not run */
static void
nothing_free(void)
{
	range(4, 0x80000000ULL, 0x280000000ULL);
	range(EfiConventionalMemory, 0x40001000ULL, 0x41fff000ULL);     /* (31.99 MB) */
	CHECK(choose() == 0 && win_size == 0, "no window: %#llx + %#llx", (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(claim_count == 0, "the firmware is not asked for a window of nothing");
	CHECK(strstr(said, "no free range of 32 MB") != NULL, "and why is said: %s", said);
}

/* the firmware refuses the claim (the range is not free after all), or has no map: no window */
static void
firmware_says_no(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	claim_status = EFI_ERROR_BIT | 14;
	CHECK(choose() == 0 && win_size == 0, "a claim that is refused is no window");
	CHECK(claim_count == 1, "and no other memory is asked for after it");
	claim_status = 0;
	map_status = EFI_ERROR_BIT | 2;
	CHECK(choose() == 0 && win_size == 0 && strstr(said, "GetMemoryMap failed") != NULL, "nor is there one without a map: %s", said);
	map_status = 0;
	CHECK(choose() == 1 && win_base == 0x100000000ULL, "once both work, there is");
}

/* no memory under 4 GB to be had: the window stands, the kernel is told there is none */
static void
no_low_memory(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	low_status = EFI_ERROR_BIT | 9;
	CHECK(choose() == 1 && win_size == 2 * GB && low_dma == 0, "the window without it: low memory at %#llx", (unsigned long long)low_dma);
	sound();
}

/* the SM7150 phones' map: the largest free block begins under 4 GB and takes all the memory there (Mi 9T: window 0xa2000000): the
 * low memory comes from the window's start, and the window moves up behind it */
static void
window_under_4gb(void)
{
	range(EfiConventionalMemory, 0xa2000000ULL, 0xf0000000ULL);
	low_status = EFI_ERROR_BIT | 9;
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL, "low memory is the block's first bytes: %#llx", (unsigned long long)low_dma);
	CHECK(win_base == 0xa2000000ULL + LOW_DMA_SIZE && win_size == 0xf0000000ULL - win_base, "the window follows it: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK((win_base & (BASE_ALIGN - 1)) == 0 && (win_size & (BASE_ALIGN - 1)) == 0, "still whole blocks");
}

/* "physbase" in the payload (a testing aid): the window is put there, whatever the map says */
static void
forced_base(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	payload.forced_base = 0x200000000ULL;
	CHECK(choose() == 1 && win_base == 0x200000000ULL && win_size == MAX_MEM_SIZE, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/*
 * "ram_extra=" (window.c): off by default; 1 cuts the window's end at 2 MB instead of 32 MB, 2 keeps 32 MB of low memory
 * instead of 128 MB, carved from the window's start. The map is the SM7150's with the payload where this build has it
 * (0xf0000000): one free block under it from 0xa2000000, ending 1 MB short of it so the end is not a whole block.
 */
static void
sm7150_like_map(void)
{
	range(EfiConventionalMemory, 0xa2000000ULL, 0xefd00000ULL);
	range(0, 0xefd00000ULL, 0xf4000000ULL);
	range(EfiConventionalMemory, 0xf4000000ULL, 0xf8000000ULL);
	low_status = EFI_ERROR_BIT | 9;           /* (the firmware has nothing under 4 GB outside the window) */
}

static void
ram_extra_off(void)
{
	sm7150_like_map();
	payload.cmdline = "cpus=6 serial=3";
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL, "low memory carved: %#llx", (unsigned long long)low_dma);
	CHECK(win_base == 0xa2000000ULL + LOW_DMA_SIZE && win_base + win_size == 0xee000000ULL, "as before: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(low_dma_size == LOW_DMA_SIZE, "128 MB");
	CHECK(strstr(said, "ram: window") != NULL, "what the window and the gate give is said (print() here copies its format): %s", said);
	CHECK(strstr(said, "WARNING") == NULL, "no warning for a payload in reserved memory");
}

static void
ram_extra_tail(void)
{
	sm7150_like_map();
	payload.cmdline = "cpus=6 ram_extra=1";
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL && low_dma_size == LOW_DMA_SIZE, "low memory as before: %#llx", (unsigned long long)low_dma);
	CHECK(win_base == 0xa2000000ULL + LOW_DMA_SIZE && win_base + win_size == 0xefc00000ULL, "the end moved to 2 MB: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK((win_base & (BASE_ALIGN - 1)) == 0 && (win_size & (TAIL_ALIGN_EXTRA - 1)) == 0, "the base is a whole block, the end 2 MB");
	CHECK(claims[0].how == AllocateAddress && claims[0].at == 0xa2000000ULL && claims[0].pages == (0xefc00000ULL - 0xa2000000ULL) >> 12,
	    "the firmware was asked for exactly the window");
}

static void
ram_extra_lowdma(void)
{
	sm7150_like_map();
	payload.cmdline = "ram_extra=2";
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL && low_dma_size == LOW_DMA_SIZE_SMALL, "32 MB carved: %#llx", (unsigned long long)low_dma);
	CHECK(win_base == 0xa2000000ULL + 0x2000000ULL && win_base + win_size == 0xee000000ULL, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	CHECK(claim_count == 1, "the firmware is asked for the window only: %u claims", claim_count);
	CHECK(strstr(said, "low DMA memory %x size %d MB") != NULL, "said: %s", said);
}

/* the firmware has memory under 4 GB outside the window: with ram_extra=2 it is left alone (the carve comes first) */
static void
ram_extra_lowdma_leaves_firmware_blocks(void)
{
	sm7150_like_map();
	low_status = 0;
	payload.cmdline = "ram_extra=2";
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL && claim_count == 1, "carved, not asked for: %#llx, %u claims", (unsigned long long)low_dma, claim_count);
}

static void
ram_extra_both(void)
{
	sm7150_like_map();
	payload.cmdline = "ram_extra=3 cpus=6";
	CHECK(choose() == 1 && low_dma == 0xa2000000ULL && win_base == 0xa4000000ULL && win_base + win_size == 0xefc00000ULL, "%#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(win_size == 0xefc00000ULL - 0xa4000000ULL, "all of it: %#llx", (unsigned long long)win_size);
}

/* a window above 4 GB (no carve): the firmware's block is 32 MB asked for with ram_extra=2 */
static void
ram_extra_lowdma_firmware(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x1f8c00000ULL);
	range(0, 0x1f8c00000ULL, 0x1fcc00000ULL);
	payload.cmdline = "ram_extra=2";
	CHECK(choose() == 1 && win_base == 0x100000000ULL && win_base + win_size == 0x1f8000000ULL, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	CHECK(claim_count == 2 && claims[1].how == AllocateMaxAddress && claims[1].pages == LOW_DMA_SIZE_SMALL >> 12 && low_dma == 0x90000000ULL,
	    "32 MB from the firmware: %llu pages", (unsigned long long)claims[1].pages);
}

/* the argument must be a word of its own, and a number */
static void
ram_extra_word(void)
{
	CHECK(ram_extra_gate(NULL) == 0 && ram_extra_gate("") == 0, "none");
	CHECK(ram_extra_gate("xram_extra=3") == 0 && ram_extra_gate("ram_extra=") == 0 && ram_extra_gate("ram_extra=x") == 0, "not one");
	CHECK(ram_extra_gate("ram_extra=1") == 1 && ram_extra_gate("a ram_extra=2 b") == 2 && ram_extra_gate("ram_extra=3") == 3, "the number");
	CHECK(ram_extra_gate("ram_extra=4") == 0 && ram_extra_gate("ram_extra=255") == 3 && ram_extra_gate("ram_extra=99999999999999") != 0xffffffffu, "only the bits known");
	CHECK(ram_extra_gate("rd=md0 ram_extra=2") == 2, "after others");
}

/* the window is chosen once: another argument later is said, and changes nothing */
static void
ram_extra_late(void)
{
	sm7150_like_map();
	payload.cmdline = "";
	CHECK(choose() == 1, "chosen");
	uint64_t base = win_base, size = win_size;
	payload.cmdline = "ram_extra=3";
	CHECK(choose() == 1 && win_base == base && win_size == size, "unchanged");
	CHECK(strstr(said, "asked, but this loader session chose its window with") != NULL, "said: %s", said);
}

/* a loader built without the board's -DPAYLOAD_BASE: the payload address is in free RAM, a reserved block of its size ends the map */
static void
payload_base_wrong(void)
{
	range(EfiConventionalMemory, 0xa2000000ULL, 0x1f8c00000ULL);
	range(0, 0x1f8c00000ULL, 0x1fcc00000ULL);
	payload.cmdline = "";
	CHECK(choose() == 1, "a window is found");
	CHECK(strstr(said, "ram: WARNING: the payload address") != NULL, "said: %s", said);
}

/*
 * "getvar result": the last command's line, formatted apart from the log -- a run leaves the log full, and a line taken
 * from it came back empty ("result: "), which bench took for a run that had ended -- and at most 63 letters of it
 */
static void
result_line(void)
{
	static char what[100];

	log_len = 5;
	set_result("running", 1, 2);
	CHECK(strcmp(last_result, "running 1 2") == 0 && log_len == 5, "\"%s\", log %u", last_result, log_len);
	log_len = sizeof(log_buf) - 1;          /* (full: what print() would put there is dropped) */
	set_result("hung", 1234, 0xabc);
	CHECK(strcmp(last_result, "hung 1234 abc") == 0, "with the log full: \"%s\"", last_result);
	CHECK(log_len == sizeof(log_buf) - 1, "and the log is as it was: %u", log_len);
	for (size_t length = 1; length < sizeof(what); length++) {
		size_t kept = length + 4 < 63 ? length + 4 : 63;        /* (" 0 0" after it) */

		memset(what, 'a', length);
		what[length] = 0;
		memset(last_result, '#', sizeof(last_result));
		set_result(what, 0, 0);
		CHECK(strlen(last_result) == kept && memcmp(last_result, what, kept < length ? kept : length) == 0,
		    "a word of %zu letters: %zu kept, %zu are", length, kept, strlen(last_result));
	}
}

/* "getvar screen", and every line format_into() makes: the loader's %s %d %x of 64-bit values, cut to fit and ended */
static void
format_lines(void)
{
	char text[16];

	format_into(text, sizeof(text), "%d %d %d", (uint64_t)1080, (uint64_t)2400, (uint64_t)4352);
	CHECK(strcmp(text, "1080 2400 4352") == 0, "\"%s\"", text);
	format_into(text, sizeof(text), "%x|%s|%%|%d", (uint64_t)0xdeadbeefULL, "ab", (uint64_t)0);
	CHECK(strcmp(text, "deadbeef|ab|%|0") == 0, "\"%s\"", text);
	format_into(text, sizeof(text), "%d", (uint64_t)18446744073709551615ULL);
	CHECK(strcmp(text, "184467440737095") == 0, "cut to 15 letters and ended: \"%s\"", text);
	format_into(text, 1, "%s", "anything");
	CHECK(text[0] == 0, "no room but for its end");
	memset(text, '#', sizeof(text));
	format_into(text, 0, "%s", "anything");
	CHECK(text[0] == '#', "no room at all: nothing written");
	format_into(text, sizeof(text), "ab%");
	CHECK(strcmp(text, "ab") == 0, "a '%%' at the end: nothing read after it: \"%s\"", text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "result_line", result_line }, { "format_lines", format_lines },
		{ "phone_8gb", phone_8gb }, { "payload_near_the_end", payload_near_the_end }, { "ends_are_cut", ends_are_cut },
		{ "more_than_the_kernel_takes", more_than_the_kernel_takes }, { "largest_free_range", largest_free_range },
		{ "longer_descriptors", longer_descriptors }, { "nothing_free", nothing_free }, { "firmware_says_no", firmware_says_no },
		{ "no_low_memory", no_low_memory }, { "window_under_4gb", window_under_4gb }, { "forced_base", forced_base }, { "up_to_the_payload", up_to_the_payload },
		{ "payload_in_the_middle", payload_in_the_middle }, { "ram_extra_off", ram_extra_off }, { "ram_extra_tail", ram_extra_tail },
		{ "ram_extra_lowdma", ram_extra_lowdma }, { "ram_extra_lowdma_leaves_firmware_blocks", ram_extra_lowdma_leaves_firmware_blocks },
		{ "ram_extra_both", ram_extra_both }, { "ram_extra_lowdma_firmware", ram_extra_lowdma_firmware }, { "ram_extra_word", ram_extra_word },
		{ "ram_extra_late", ram_extra_late }, { "payload_base_wrong", payload_base_wrong }, { "ends_in_the_payload", ends_in_the_payload }, { "memory_map_said", memory_map_said },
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
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
