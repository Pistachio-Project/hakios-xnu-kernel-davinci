/*
 * The kernel's own UFS driver (board/ufshc.c), as board/ufs.c uses it.
 */
#ifndef _HAKIOS_UFSHC_H_
#define _HAKIOS_UFSHC_H_

#include <stdbool.h>
#include <stdint.h>

/* what the loader's page says about it (struct loader_block's native sections) */
struct ufshc_loader {
	uint64_t hc_pa;                         /* the controller's registers; 0: not offered */
	uint64_t area_pa;                       /* the loader's memory for this kernel's list and command descriptors */
	uint32_t area_size, ucd_offset, ucd_size, slots;
	uint32_t uefi_lo, uefi_hi;              /* UEFI's list */
	volatile uint32_t *take_back;           /* the loader's: it takes the controller back, send nothing more */
	volatile uint32_t *list_in;             /* this kernel's: its list is in */
	uint32_t *switched_in, *switched_out;
	volatile uint32_t *cnr_at_switch;       /* this kernel's: UTRLCNR when its list went in */
	volatile uint32_t *quiet;               /* this kernel's: 1 = it saw take_back, drained, synchronized (NULL: not offered) */
};

bool ufshc_probe(const struct ufshc_loader *loader, bool only);
bool ufshc_available(void);
void ufshc_set_luns(uint32_t mask);
int ufshc_switch_in(bool prove);
int ufshc_switch_out(const char *why);
bool ufshc_list_in(void);
int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len);
/*
 * The same read, its bytes scattered over pieces of memory in order: seg[0] gets the first seg[0].len
 * bytes, seg[1] the next, and so on (the lengths add up to at least len). Each piece is a kernel
 * address that stays valid for the whole call -- board/ufs.c passes pages of a file's UPL reached
 * through the physical aperture, so that a read of non-contiguous pages is still one stream of
 * commands with several slots in flight. Nothing is mapped or kept after the call returns.
 */
struct ufshc_seg {
	uint8_t *va;
	uint64_t len;
};
int ufshc_readv(uint8_t lun, uint64_t offset, const struct ufshc_seg *seg, uint32_t nseg, uint64_t len);
/*
 * Writes (boot-arg ufs_native_write=0|1|2, default 0). Absolute 4096-byte blocks of LUN 0; only inside the
 * window the gate allows: gate 1 the last 64 MiB of the darwin partition (blocks 15288315..15304698), gate 2
 * the data window (12158976..15304698). Each returns 0 or an errno (EPERM: outside the window or gate 0).
 */
int ufshc_write(uint64_t lba, uint32_t nblocks, const void *buf /* kernel VA; copied, any alignment */, bool fua);
int ufshc_sync(void);                                   /* SYNCHRONIZE CACHE of LUN 0, if anything was written since the last one */
bool ufshc_write_allowed(uint64_t lba, uint32_t nblocks);
int ufshc_write_gate(void);                             /* 0 off, 1 scratch, 2 data window (0 until the GPT has been checked) */
void ufshc_report(const char *when);
bool ufshc_irq_armed(void);                             /* completions come by interrupt right now (ufs_native_irq=1, this kernel's list in) */
void hakios_ufs_quiesce(void);

/* keep a line for the end-of-run replay ("what happened in this run, again") */
void ufshc_keep(const char *line);

#endif
