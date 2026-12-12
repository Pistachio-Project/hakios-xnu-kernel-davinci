/* Part of the loader (included by loader.c, not compiled alone): the kernel's memory: the firmware's map and the block chosen from it. */
/* ------------------------------------------------------------------------ */
/* Running the kernel                                                       */

static efi_gop *GOP;
/* The display handed to the kernel: the firmware's, or one we set up ourselves (QEMU). base 0 = none. */
static struct {
	uint64_t base;
	uint32_t width, height, stride;
} SCREEN;
static uint64_t win_base, win_size; /* XNU's physical memory window, claimed once */
static uint64_t resident_rd_size;   /* root image kept at win_base + RESIDENT_RD_OFFSET, 0 if none */
static uint64_t download_ramdisk_patch; /* "oem ramdisk patch": where the next download goes in it */
#define RAMDISK_CRC_CHUNK (256ULL << 20)
static char last_result[64] = "idle";

/* "getvar result": what the last command that runs the kernel came to, WHAT A (decimal) B (hex), at most 63 letters */
static void
set_result(const char *what, uint64_t a, uint64_t b)
{
	format_into(last_result, sizeof(last_result), "%s %d %x", what, a, b);
}

/* Every range of the firmware's memory map of 1 MB or more, and the total of each type. */
static void
print_memory_map(void)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size, totals[16];
	uint32_t desc_ver;

	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return;
	}
	memset(totals, 0, sizeof(totals));
	print("memory map (type 7 = free, 1/2 = loader, 3/4 = boot services, 5/6 = runtime, 0 = reserved):\n");
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);

		if (d->type < 16) {
			totals[d->type] += d->pages << 12;
		}
		if (d->pages >= 256) {
			print("  %x - %x  type %d  %d MB\n", d->phys_start, d->phys_start + (d->pages << 12), (uint64_t)d->type,
			    d->pages >> 8);
		}
	}
	for (int t = 0; t < 16; t++) {
		if (totals[t] != 0) {
			print("  total of type %d: %d MB\n", (uint64_t)t, totals[t] >> 20);
		}
	}
}

#define LOW_DMA_SIZE        0x8000000ULL    /* 128 MB: the sound (64 KiB), the Wi-Fi chip's firmware, its memory and rings, the driver's buffers (124 MB from 4 MB on; 60 ran out before the first receive buffers: run wifi22) */
static uint64_t low_dma;
/* how much of it was kept: LOW_DMA_SIZE, or LOW_DMA_SIZE_SMALL when "ram_extra" bit 2 asked for less (kernel: lowdma_mb=) */
static uint64_t low_dma_size = LOW_DMA_SIZE;

/*
 * "ram_extra=N" in the payload's boot arguments (default off, N = 0): more of the free RAM for the kernel, each part
 * only from the one free block the window is already in (nothing of the firmware's or any secure carveout):
 *   1  the window's end is cut at 2 MB, not 32 MB (the kernel maps the tail of its memory in smaller blocks and pages:
 *      the last 1 MB is already cut off for the panic log, and the base is what must stay a multiple of BASE_ALIGN)
 *   2  the low DMA memory is LOW_DMA_SIZE_SMALL (32 MB), carved from the window's start when the window begins under
 *      4 GB, instead of LOW_DMA_SIZE (128 MB); its only user on the SM7150 boards, the RMTFS buffer at 4 MB on, needs 10
 * (3 = both). Read when the window is chosen, which is once per loader session: a loader that has chosen its window
 * already says so when the argument is not the one it chose with; restart it ("bench reboot") and send the resident
 * image again (it sits at the window's start + RESIDENT_RD_OFFSET).
 * The window is chosen by the first command that needs it, and "oem ramdisk" (bench ramdisk, and bench's resend of
 * the resident image after a loader restart) comes before the run's payload is sent: it reads the cmdline of whatever
 * payload the payload area holds then (the last session's, or none). So the argument of the run's own payload only
 * counts when nothing chose the window before it; for a fixed choice build the loader with -DRAM_EXTRA_DEFAULT=N,
 * the value when the cmdline has no "ram_extra=" (0 when not given: off).
 */
#ifndef RAM_EXTRA_DEFAULT
#define RAM_EXTRA_DEFAULT   0u
#endif
#define RAM_EXTRA_TAIL      1u
#define RAM_EXTRA_LOWDMA    2u
#define LOW_DMA_SIZE_SMALL  0x2000000ULL
#define TAIL_ALIGN_EXTRA    0x200000ULL     /* 2 MB: the kernel's L2 block is 32 MB, but a tail of pages and 2 MB blocks maps */
static unsigned ram_extra_used;

/* the number of "ram_extra=" as a word of CMDLINE (decimal; "ram_extra=" alone is 0), RAM_EXTRA_DEFAULT if there is none */
static unsigned
ram_extra_gate(const char *cmdline)
{
	static const char key[] = "ram_extra=";

	for (const char *c = cmdline ? cmdline : ""; *c; c++) {
		unsigned k = 0, v = 0;

		if (c != cmdline && c[-1] != ' ') {
			continue;
		}
		while (key[k] && c[k] == key[k]) {
			k++;
		}
		if (key[k] != 0) {
			continue;
		}
		for (const char *d = c + k; *d >= '0' && *d <= '9' && v < 100; d++) {
			v = v * 10 + (unsigned)(*d - '0');
		}
		return v & (RAM_EXTRA_TAIL | RAM_EXTRA_LOWDMA);
	}
	return (unsigned)(RAM_EXTRA_DEFAULT) & (RAM_EXTRA_TAIL | RAM_EXTRA_LOWDMA);
}

static int
choose_window(const struct payload_info *pi)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size;
	uint32_t desc_ver;
	uint64_t best_base = 0, best_size = 0;
	uint64_t pay_lo = PAYLOAD_BASE, pay_hi = PAYLOAD_BASE + PAYLOAD_MAX_SIZE;
	unsigned gate = ram_extra_gate(pi->cmdline);
	uint64_t best_tail_extra = 0, top_reserved_lo = 0, top_end = 0;
	int payload_in_free = 0;

	if (win_size != 0) {
		if (gate != ram_extra_used) {
			print("ram: ram_extra=%d asked, but this loader session chose its window with ram_extra=%d (restart the loader)\n",
			    (uint64_t)gate, (uint64_t)ram_extra_used);
		}
		return 1;
	}
	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return 0;
	}
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);
		uint64_t end = d->phys_start + (d->pages << 12);

		/* (for the check of the payload's address below: the top of the map, and a reserved block of the payload's size at it) */
		if (end > top_end) {
			top_end = end;
			top_reserved_lo = (d->type == 0 && end - d->phys_start == PAYLOAD_MAX_SIZE) ? d->phys_start : 0;
		}
		if (d->type != EfiConventionalMemory) {
			continue;
		}
		uint64_t lo = d->phys_start, hi = d->phys_start + (d->pages << 12);
		/* the payload sits in RAM that UEFI may consider free: stay clear of it */
		if (lo < pay_hi && hi > pay_lo) {
			payload_in_free = 1;
			/* (the larger of what is left below it and above it; either may be nothing, and neither sum wraps) */
			uint64_t below = pay_lo > lo ? pay_lo - lo : 0, above = hi > pay_hi ? hi - pay_hi : 0;

			if (below > above) {           /* (the same: above it, as before) */
				hi = pay_lo;
			} else {
				lo = pay_hi;
			}
		}
		lo = (lo + BASE_ALIGN - 1) & ~(BASE_ALIGN - 1);
		uint64_t hi_whole = hi & ~(BASE_ALIGN - 1), hi_small = hi & ~(TAIL_ALIGN_EXTRA - 1);
		hi = (gate & RAM_EXTRA_TAIL) ? hi_small : hi_whole;
		if (hi_whole > lo && hi - lo > best_size) {      /* (a block of 32 MB at least, whatever the end) */
			best_base = lo;
			best_size = hi - lo;
			best_tail_extra = hi_small > hi_whole ? hi_small - hi_whole : 0;    /* (what ram_extra=1 adds to this block, if it is not taken) */
		}
	}
	print("largest free block %x size %x\n", best_base, best_size);
	/*
	 * A loader built without this board's -DPAYLOAD_BASE (conventions.h) splits the big free block at its default
	 * 0xF0000000 and the kernel gets the larger half only (4159 MB of 5.4 GB on the Mi 9T, 2026-12-12): say so when
	 * the payload's address lies in free RAM while a reserved block of the payload's size ends the map.
	 */
	if (payload_in_free && top_reserved_lo != 0 && top_reserved_lo != PAYLOAD_BASE) {
		print("ram: WARNING: the payload address %x (-DPAYLOAD_BASE) is in free RAM, but the map reserves %x bytes at %x: loader built without -DPAYLOAD_BASE=%xULL?\n",
		    PAYLOAD_BASE, (uint64_t)PAYLOAD_MAX_SIZE, top_reserved_lo, top_reserved_lo);
	}
	if (pi->forced_base != 0 && (pi->forced_base & (BASE_ALIGN - 1)) != 0) {
		/* (the kernel maps its memory in blocks of that size from its base: a base between two is none it can take) */
		print("physbase %x is not a multiple of %x: not taken\n", pi->forced_base, (uint64_t)BASE_ALIGN);
	} else if (pi->forced_base != 0) {
		best_base = pi->forced_base;
		best_size = MAX_MEM_SIZE;
	}
	if (best_size > MAX_MEM_SIZE) {
		best_size = MAX_MEM_SIZE;
	}
	if (best_size == 0) {
		/* (said here: what a firmware answers to a claim of no pages at address 0 is its own affair) */
		print("no free range of 32 MB in the firmware's memory map: the kernel has nowhere to run (\"oem memmap\" shows the map)\n");
		return 0;
	}
	/* UEFI stays alive while the kernel runs, so the kernel must own all of its window. */
	uint64_t claim = best_base;
	efi_status s = BS->allocate_pages(AllocateAddress, EfiLoaderData, best_size >> 12, &claim);
	print("phys window %x size %x, claim status %x\n", best_base, best_size, s);
	if (EFI_ERROR(s)) {
		return 0;
	}
	win_base = best_base;
	win_size = best_size;
	ram_extra_used = gate;
	low_dma_size = (gate & RAM_EXTRA_LOWDMA) ? LOW_DMA_SIZE_SMALL : LOW_DMA_SIZE;
	/* what was asked for, what it gives, and what is left (look-only: "ram_extra=" 1 and 2 are the only things that change the window) */
	print("ram: window %d MB at %x, ram_extra=%d (1: end at 2 MB %s, +%d MB; 2: low DMA %d MB instead of %d MB %s, +%d MB)\n",
	    best_size >> 20, best_base, (uint64_t)gate, (gate & RAM_EXTRA_TAIL) ? "taken" : "not taken", best_tail_extra >> 20,
	    (uint64_t)(LOW_DMA_SIZE_SMALL >> 20), (uint64_t)(LOW_DMA_SIZE >> 20), (gate & RAM_EXTRA_LOWDMA) ? "taken" : "not taken",
	    (uint64_t)((LOW_DMA_SIZE - LOW_DMA_SIZE_SMALL) >> 20));
	/*
	 * Memory below 4 GB for devices that take only 32-bit addresses (the audio DSP's buffers): every
	 * page of the kernel's window is above. Once, kept for the kernel (UEFI stays alive), and handed to
	 * it as boot-arg lowdma=<address> (low_dma_size bytes).
	 */
	if (low_dma == 0) {
		uint64_t at = 0;
		/*
		 * (ram_extra=2: the smaller pool comes from the window's start when the window begins under 4 GB, and not from
		 * the firmware: below 4 GB the firmware's free blocks outside the window are the Android RAM banks, where one
		 * holds a live firmware table, and "AllocateMaxAddress" would pick the highest block that fits, which is the edge
		 * of a no-map carveout. Only the block the window is in is used.)
		 */
		int can_carve = win_base + low_dma_size <= 0x100000000ULL && win_size > low_dma_size + RESIDENT_RD_OFFSET + RESIDENT_RD_RESERVE;
		int carve_first = (gate & RAM_EXTRA_LOWDMA) && can_carve;

		if (!carve_first) {
			at = 0xFFFFFFFFULL;
			if (EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, low_dma_size >> 12, &at))) {
				at = 0;
			}
		}
		if (at != 0 && at < pay_hi && at + low_dma_size > pay_lo) {
			/* (over the payload, which UEFI may count as free: the devices would write into the next run's) */
			BS->free_pages(at, low_dma_size >> 12);
			at = pay_lo - 1;
			if (pay_lo <= low_dma_size ||
			    EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, low_dma_size >> 12, &at))) {
				at = 0;
			}
		}
		if (at == 0 && can_carve) {
			/*
			 * (the window itself starts under 4 GB and took all the free memory there, as on the SM7150 phones with
			 * the window at 0xa2000000: its first low_dma_size bytes, claimed already, become the low memory, and the
			 * kernel's RAM starts after them; both are multiples of BASE_ALIGN)
			 */
			at = win_base;
			win_base += low_dma_size;
			win_size -= low_dma_size;
			print("low DMA memory carved from the window's start: kernel RAM now %x size %x\n", win_base, win_size);
		}
		low_dma = at;
		print("low DMA memory %x size %d MB\n", low_dma, low_dma_size >> 20);
	}
	return 1;
}
