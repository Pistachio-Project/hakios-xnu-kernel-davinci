/*
 * This phone's GPU driver (drivers/board/adreno_a618.c) cannot be built for the host whole: its registers and TrustZone
 * calls are ARM instructions. So a618_gpu_unmap() is cut out of it unchanged (run.sh, unmap.h) and run with the page
 * tables it uses (drivers/board/adreno_space.h) against an SMMU that answers, answers late, or never does.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
#define PAGE_SIZE               16384
#define KERN_SUCCESS            0
#define KMA_KOBJECT             0
#define KMA_ZERO                0
#define KMA_DATA                0
#define VM_KERN_MEMORY_IOKIT    0
#define PTE_PAGE                3ull
#define PTE_TABLE               3ull
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_CORE                0ull
#define SPACE_TABLES            2064
#define kvtophys(va)            ((uint64_t)(va))
#define kmem_alloc(map, at, size, flags, tag) \
	((*(at) = (vm_offset_t)aligned_alloc(PAGE_SIZE, (size))) == 0 ? 1 : (memset((void *)*(at), 0, (size)), KERN_SUCCESS))

static unsigned flushed;                /* tables written out to memory */
static void to_memory(vm_offset_t start, uint64_t size) { (void)start; flushed += size == 4096; }
#include "adreno_space.h"

#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
static struct { uint64_t base; } smmu;
static struct gpu_space core_space = { .name = "the core's", .context = 5 };
static bool gpu_kept = true;
static uint32_t smmu_context(struct gpu_space *space) { (void)space; return 0; }

static unsigned register_uses, delayed, answers_after;  /* the SMMU is busy until so many microseconds were waited */
static uint32_t invalidated;
static uint32_t rd(uint64_t a) { register_uses++; return a == SMMU_CB_TLBSTATUS && delayed < answers_after; }
static void wr(uint64_t a, uint32_t v) { register_uses++; if (a == SMMU_CB_TLBIASID) { invalidated = v; } }
static void delay(int us) { delayed += (unsigned)us; }
#pragma GCC diagnostic ignored "-Wformat"        /* (the kernel's uint64_t is long long) */
#include "unmap.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

int
main(void)
{
	/* 64 MB: 32 tables at the last level, the one above and the root */
	for (uint64_t at = 0; at < 64u << 20; at += 4096) {
		CHECK(space_map(&core_space, 0x20000000 + at, 0x80000000 + at, PTE_CORE));
	}
	space_commit(&core_space);
	CHECK(core_space.table_count == 34 && flushed == 34);
	flushed = 0;
	space_commit(&core_space);
	CHECK(flushed == 0);                    /* nothing changed: nothing written out */

	CHECK(a618_gpu_unmap(0x20000000, 0x10000) && invalidated == 5);
	CHECK(flushed == 1);                    /* the one table that changed */
	CHECK((core_space.tables[2].table[15]) == 0 && core_space.tables[2].table[16] != 0);

	answers_after = 5000;
	CHECK(a618_gpu_unmap(0x20010000, 0x1000) && delayed >= 5000);

	answers_after = ~0u;                    /* never: the pages must not go back to the system */
	delayed = 0;
	CHECK(!a618_gpu_unmap(0x20011000, 0x1000) && delayed <= 10000);

	gpu_kept = false;                       /* the GPU given back: its registers are left alone */
	register_uses = 0;
	CHECK(a618_gpu_unmap(0x20012000, 0x1000) && register_uses == 0);
	return failures != 0;
}
