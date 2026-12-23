/*
 * The page tables of the GPU's SMMU, for adreno.c and adreno_a618.c alike. The file that includes this defines
 * SPACE_TABLES, the PTE_ bits and to_memory() first.
 */
#ifndef HAKIOS_ADRENO_SPACE_H
#define HAKIOS_ADRENO_SPACE_H

struct gpu_space {
	const char *name;
	uint32_t context;               /* which of the SMMU's */
	uint32_t control;               /* bits of its control register besides the usual */
	uint32_t table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;           /* since it was last written out of this processor's cache (space_commit()) */
	} tables[SPACE_TABLES];
	uint64_t *last_entry, *last_table;      /* the level 2 entry looked up last, and its table */
	uint32_t last_changed;                  /* the table an entry was written in last */
};

static uint64_t *
space_new_table(struct gpu_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		spare_left = PAGE_SIZE / 4096;
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096 * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	/*
	 * (zeroed in this processor's cache: memory under it holds whatever was there before. Once an entry leads here
	 * the SMMU reads that, so it goes out with the next commit even if nothing is ever written into it -- a mapping
	 * that fails at the level below leaves it so)
	 */
	space->tables[space->table_count].changed = true;
	space->tables[space->table_count++].table = table;
	return table;
}

/* An entry of one of the tables has been written: that table is to go out to memory. */
static void
space_changed(struct gpu_space *space, const uint64_t *entry)
{
	if ((uintptr_t)entry - (uintptr_t)space->tables[space->last_changed].table < 4096) {
		space->tables[space->last_changed].changed = true;      /* page after page of one buffer */
		return;
	}
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096) {
			space->tables[i].changed = true;
			space->last_changed = i;
			return;
		}
	}
}

/* The SMMU reads the tables from memory, not from this processor's cache. */
static void
space_commit(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			to_memory((vm_offset_t)space->tables[i].table, 4096);
			space->tables[i].changed = false;
		}
	}
}

/* The table an entry of a higher table leads to; made if the entry is empty and `make'. */
static uint64_t *
space_next(struct gpu_space *space, uint64_t *entry, bool make)
{
	uint64_t *table;

	if (*entry & 1) {
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (*entry & PTE_ADDRESS)) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	if (!make) {
		return NULL;
	}
	table = space_new_table(space);
	if (table != NULL) {
		*entry = kvtophys((vm_offset_t)table) | PTE_TABLE;
		space_changed(space, entry);
	}
	return table;
}

/* One 4K page; with phys and attributes 0, none there any more (an address without tables had none: none are made for it). */
static bool
space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	bool unmap = phys == 0 && attributes == 0;
	uint64_t *level2, *level3;

	if (address >> 39) {
		return false;
	}
	if (space->root == NULL && (unmap || (space->root = space_new_table(space)) == NULL)) {
		return unmap;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff], !unmap);
	if (level2 == NULL) {
		return unmap;
	}
	if (space->last_entry == &level2[address >> 21 & 0x1ff]) {
		level3 = space->last_table;             /* page after page of one buffer: the same table */
	} else {
		level3 = space_next(space, &level2[address >> 21 & 0x1ff], !unmap);
		space->last_entry = &level2[address >> 21 & 0x1ff];
		space->last_table = level3;
	}
	if (level3 == NULL) {
		space->last_entry = NULL;
		return unmap;
	}
	level3[address >> 12 & 0x1ff] = unmap ? 0 : phys | attributes | PTE_PAGE;
	space_changed(space, level3);
	return true;
}

#endif /* HAKIOS_ADRENO_SPACE_H */
