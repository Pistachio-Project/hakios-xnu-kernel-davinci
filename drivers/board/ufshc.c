/*
 * The phone's UFS host controller, driven from this kernel -- read only, next to UEFI's driver.
 *
 * Reading the storage through the loader (board/ufs.c) is one request at a time: Qualcomm's
 * UFSDxe reads synchronously on core 0, and its transfer request list has room for one request
 * only (UTRLBA points at a single descriptor, with UFSDxe's command descriptor right behind it,
 * where slots 8.. would be). The controller takes 32 at once. So for the length of a run this
 * kernel puts a list of its own into the controller: with nothing in flight, the list is stopped
 * (UTRLRSR 0), UTRLBA/UTRLBAU are pointed at the new one, the list is started again; at the end
 * (hakios_ufs_quiesce, from loader_return), what is in flight is waited for, the list stopped,
 * UEFI's address written back, the list started. The list and its command descriptors are in
 * memory the loader owns (it offers it in its page, with UEFI's address); the loader checks the
 * address on every way back from a run and puts UEFI's back itself if the kernel did not
 * (xnuloader/loader.c, hc_take_back), and neither reads nor writes for the kernel or for its log
 * while another list is in. While this kernel's list is in, it asks the loader for nothing.
 *
 * Nothing else of the controller is changed: no reset, no link startup, no UIC command, no
 * clock or power setting; and no interrupt enable or aggregation either, unless the boot-arg
 * ufs_native_irq is 1 (the default since 2026-12-12; ufs_native_irq=0 is the old polling): then, only while this kernel's list is in, IE is UTRCE and
 * UTRIACR 0, UEFI's values saved first and written back (SPI masked before) on every way out; the task management list is not
 * touched; IS and UTRLCNR are only read. UTRLCLR is written only to clear this kernel's own
 * slots when they do not finish at the end.
 *
 * WRITES (ufs_native_write=0|1|2, default 2 since 2026-12-12: the data volume; 0: none, the old read-only
 * driver; the gate still opens only after the GPT check below passes, so a phone with another layout stays at 0). The driver can also write, to two windows of
 * LUN 0 and nowhere else: gate 1 the SCRATCH (the last 64 MiB of the darwin partition, for a test
 * that must not hurt anything), gate 2 the DATA VOLUME (blocks 3145728.. of the partition, ~12 GiB,
 * past the system volume, the cryptexes and var_store's blocks, and up to but NOT including the
 * scratch: absolute 12158976..15288314, 3129339 blocks; the scratch is gate 1's alone). The gate stays 0 until the GPT has
 * been read back through this driver after its list is in (ufshc_switch_in, first time) and its
 * primary and backup header and table pass their CRCs and say that entry 'darwin' is exactly
 * blocks 9013248..15304698 and overlaps no other entry; the window bounds are constants of this
 * file, never taken from the disk. Only WRITE(10) (optionally FUA) and SYNCHRONIZE CACHE(10) of the
 * whole of LUN 0 are added to the whitelist, only with the gate on, and a WRITE(10) only entirely
 * inside the gate's window; the whitelist is tried on made-up writes (edges of both windows, a
 * direction of IN, other units) at the probe, and any failure shuts the gate for good. The window is
 * checked again on what the slot holds, with interrupts off, right before the doorbell. Never
 * written: the GPT, any other partition or unit, the well-known units (RPMB), attributes, flags,
 * descriptors (no query is on the list), no UNMAP, no WRITE BUFFER, no FORMAT.
 * Data buffers of a write are cleaned (dc cvac) before the doorbell and NOT invalidated after it
 * (what the controller reads from memory does not change: an invalidate there could throw away a
 * line a processor wrote to the same cache line; the lesson of ShengUfs' c1ec2b5).
 * The way commands are put together (the write and synchronize commands, the data direction, the
 * response checks) follows UniXNU's ShengUfs (BSD-2-Clause, (c) 2026 blu-sharky; NativeUfs.cpp,
 * RootCommands.h, CompletionWait.h), written anew here; NOTICE.md says so.
 * The loader's hand-over: when the loader sets take_back, this kernel (hc_watch) sends nothing more,
 * waits for what is in flight, synchronizes the cache if anything was written since the last
 * synchronize, and then says so with quiet = 1 in the shared page; the loader waits for that.
 *
 * Read only by construction (with the write gate off): a command is made in a buffer of its own, and only one that passes
 * ufshc_permitted() is ever written into a slot; what the slot then holds is read back and must
 * be the same and pass again before the doorbell is rung. The whitelist checks three things of
 * every command: the SCSI operation (READ(10)/READ(16), TEST UNIT READY, REQUEST SENSE, INQUIRY,
 * READ CAPACITY(10/16), nothing else -- no query, no task management, no NOP), the data
 * direction in the request descriptor (from the device or none, never to it), and the command
 * UPIU's flags (never W); and the logical unit: never a well-known one (REPORT LUNS, BOOT, RPMB,
 * the device), and only those reads are allowed to go to now (ufshc_set_luns: LUN 0, where the
 * Darwin volume is, unless a comparison with the loader's reads asks for more). A read's length in
 * the CDB must be what the UPIU expects. It is tried at the probe on made-up commands that must
 * pass or be refused. This file builds READ(10) and TEST UNIT READY only.
 *
 * Every slot of this list holds a whitelisted command at all times: TEST UNIT READY until it is
 * used for a read. Slot 0 is kept for the proof that the controller does read this list: after
 * every switch, before any read, slot 0's TEST UNIT READY is rung and must come back in this
 * list (its status written here). Were the controller still reading UEFI's list, the doorbell
 * would run UEFI's slot 0 instead -- so first UEFI's slot 0 must hold a read too (it does: the
 * loader's last use of the storage before a run is reading back the log it wrote), and the
 * proof costs nothing either way. Reads go in slots 1..31.
 *
 * The doorbell is rung only with interrupts off, after looking that this kernel's list is the
 * one in the controller and running, that the slot is free, and that the loader is not taking
 * the controller back (it says so in its page, then waits before it does).
 *
 * The list and the command descriptors are mapped here without caching (nothing of them is ever
 * in a cache line of this kernel's to be written back over what the controller writes); the data
 * buffers are this kernel's memory, cleaned and invalidated around every read.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>     /* assert_wait_timeout, thread_block, thread_wakeup, clear_wait (ufs_native_irq) */
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <vm/memory_types.h>
#include "kernel.h"
#include "cache.h"
#include "mmio.h"
#include "ufshc.h"
#include "log.h"

extern boolean_t pmap_valid_address(uint64_t addr);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

#define UFSHC_PHYS          (hc_at)             /* where the loader says the controller is (its SoC file's platform { } ufs) */
#define UFSHC_SIZE          0x3000

/* UFSHCI registers (JESD223). 0x38..0x48, the UIC error codes, clear when read: never read here. */
#define UFSHC_CAP           0x00
#define UFSHC_VER           0x08
#define UFSHC_HCDDID        0x10
#define UFSHC_HCPMID        0x14
#define UFSHC_AHIT          0x18
#define UFSHC_IS            0x20
#define UFSHC_IE            0x24
#define UFSHC_HCS           0x30
#define UFSHC_HCE           0x34
#define UFSHC_UTRIACR       0x4c
#define UFSHC_UTRLBA        0x50
#define UFSHC_UTRLBAU       0x54
#define UFSHC_UTRLDBR       0x58
#define UFSHC_UTRLCLR       0x5c
#define UFSHC_UTRLRSR       0x60
#define UFSHC_UTRLCNR       0x64
#define UFSHC_UTMRLBA       0x70
#define UFSHC_UTMRLBAU      0x74
#define UFSHC_UTMRLDBR      0x78
#define UFSHC_UTMRLRSR      0x80

#define CAP_NUTRS(c)        (((c) & 0x1f) + 1)
#define CAP_64AS            (1u << 24)
#define HCS_DP              (1u << 0)
#define HCS_UTRLRDY         (1u << 1)
#define IS_UTRCS            (1u << 0)           /* IS: a transfer request that asked for an interrupt has completed (write 1 to clear) */
#define IE_UTRCE            (1u << 0)           /* IE: the interrupt for that */
#define UFS_SPI_INTID       (265 + 32)          /* the host controller's SPI 265 as a GIC interrupt number */
#define IS_FATAL            ((1u << 2) | (1u << 11) | (1u << 12) | (1u << 16) | (1u << 17))  /* UE, DFES, UTPES, HCFES, SBFES */

/* the request descriptor's first word: command type, data direction */
#define UTRD_CT_MASK        0xf0000000u
#define UTRD_CT_UFS         (1u << 28)
#define UTRD_INTR           (1u << 24)          /* descriptor dw0: interrupt when this request completes (ufs_native_irq=1 only) */
#define UTRD_DD_MASK        (3u << 25)
#define UTRD_DD_NONE        (0u << 25)
#define UTRD_DD_OUT         (1u << 25)          /* host to device: never */
#define UTRD_DD_IN          (2u << 25)
#define OCS_SUCCESS         0x0
#define OCS_INVALID         0xf

#define UPIU_COMMAND        0x01
#define UPIU_RESPONSE       0x21
#define UPIU_FLAG_UNDERFLOW 0x20                /* the response's flags (byte 1): fewer bytes moved than expected */
#define UPIU_FLAG_OVERFLOW  0x40                /* ... more than expected */
#define UPIU_FLAG_READ      0x40
#define UPIU_FLAG_WRITE     0x20
#define LUN_WELL_KNOWN      0x80

#define SLOTS               32                  /* this kernel's list */
#define SLOT_PROOF          0
#define UCD_RESPONSE        512
#define UCD_PRDT            1024
#define PRD_MAX             (256u << 10)        /* the most one table entry describes */
#define SLOT_BUFFER_DEFAULT (256u << 10)
#define BLOCK               4096u               /* the logical block size of every unit here */

#define TIMEOUT_MS          10000

/*
 * The windows a write may land in, in blocks of 4096 bytes from the start of LUN 0 (absolute).
 * The darwin partition (GPT entry 33, board.dts storage { }) is 9013248..15304698. These are
 * constants and never read from the disk; the GPT is only checked to be what they say.
 */
#define DARWIN_FIRST_LBA    9013248ULL
#define DARWIN_LAST_LBA     15304698ULL
#define WINDOW_END_LBA      (DARWIN_LAST_LBA + 1)               /* exclusive: where both windows end */
#define DATA_FIRST_LBA      (DARWIN_FIRST_LBA + 3145728ULL)     /* partition-relative 3145728: 12158976 */
#define SCRATCH_FIRST_LBA   (WINDOW_END_LBA - 16384ULL)         /* the last 64 MiB: 15288315 */
_Static_assert(DATA_FIRST_LBA == 12158976ULL, "the data window starts where it was designed to");
_Static_assert(SCRATCH_FIRST_LBA == 15288315ULL, "the scratch starts where it was designed to");
_Static_assert(SCRATCH_FIRST_LBA >= DATA_FIRST_LBA, "the scratch is inside the data window");
/*
 * Gate 2 (the data volume) reaches the data window MINUS the scratch: its blocks end where the
 * scratch begins, which is also where the data node's (board/ufs.c) 3129339 blocks end. So the
 * scratch is writable at gate 1 only (the scratch test) and a file system on the node can never
 * grow into it, however it is mounted or formatted.
 */
#define DATA_END_LBA        SCRATCH_FIRST_LBA                   /* exclusive: the last block of gate 2 is 15288314 */
_Static_assert(DATA_END_LBA - DATA_FIRST_LBA == 3129339ULL, "the data volume is 3129339 blocks");

#define GATE_OFF            0
#define GATE_SCRATCH        1
#define GATE_DATA           2

struct hc_cmd {
	uint8_t upiu[32];
	uint32_t dw0;
};

struct hc_slot {
	uint32_t number;                        /* in this kernel's list */
	volatile uint32_t *utrd;                /* its descriptor (the loader's memory, not cached here) */
	volatile uint32_t *ucd;                 /* its command descriptor (likewise) */
	uint64_t ucd_pa;
	uint8_t *data;                          /* this kernel's memory, cached */
	uint64_t data_pa;
	uint8_t status, sense_key;              /* the last answer's SCSI status and sense key (hc_complete), for a retry */
};

static uint64_t hc_at;                          /* where the controller is, as the loader said */
static vm_offset_t hc;                          /* the registers */
static struct ufshc_loader hc_loader;
static uint32_t hc_list_lo, hc_list_hi;         /* this kernel's list's address */
static volatile uint32_t *hc_uefi_list;         /* UEFI's list, not cached here, only read */
static uint64_t hc_uefi_map_pa, hc_uefi_map_size;
static vm_offset_t hc_uefi_map_va;
static struct hc_slot hc_slots[SLOTS];
static uint32_t hc_nslots;                      /* slots 1..hc_nslots carry reads */
static uint32_t hc_free;                        /* bit i: hc_slots[i] free */
static uint32_t hc_retired;                     /* slots cleared without an abort: the device may yet finish their commands,
                                                 * and an answer with their tag would be taken for a new one's -- never used again */
static bool hc_proven;                          /* reads may be rung: slot 0's proof came back since the list went in (or the
                                                 * caller asked for none) */
static bool hc_lost;                            /* this kernel's list was not seen to go back: it may still be in the controller,
                                                 * and UEFI's driver is not to be asked for anything (ufshc_list_in) */
static uint32_t hc_slot_buffer = SLOT_BUFFER_DEFAULT;
static uint32_t hc_lun_mask = 1;                /* the logical units reads may go to: LUN 0 */
static bool hc_usable;
static int hc_gate_asked;                       /* ufs_native_write=: what the boot-arg asked for */
static int hc_gate;                             /* what is allowed: 0 until the GPT has been checked; then never above hc_gate_asked */
static bool hc_gate_dead;                       /* a self-test or the GPT check failed: the gate stays 0 for good */
static bool hc_gate_checked;                    /* the GPT check has been tried (once) */
static uint32_t hc_gpt_only;                    /* ufs_native_gpt=1: the GPT check (reads only) even with no writes asked */
static volatile uint32_t hc_dirty;              /* a write was rung or finished since the last SYNCHRONIZE CACHE */
static uint32_t hc_hipa;                        /* ufs_native_hipa=1: the test of a buffer above 4 GiB */
static bool hc_hipa_done;
static uint32_t hc_watch_ms = 10;               /* ufs_native_watch_ms: how often take_back is looked at during a handover; 0 = never */
/*
 * ufs_take_back_ms=N (default 1000; 10 = the old fixed look): how often take_back is looked at while no handover is pending.
 * Android has no such watcher (one OS owns the controller; completions are interrupts only). Here the loader and this kernel
 * share the controller, and the loader sets take_back from its own core with no doorbell into this kernel (no SGI in the
 * loader). The only loader path that sets it while this kernel runs is the loader's hang or did-not-start check (run.c),
 * where this kernel is hung or never began and nothing kernel-side can wake the watcher first. Every kernel-initiated
 * return (oem stop, loader_return_after, a panic) puts UEFI's list back itself (hakios_ufs_quiesce) and the loader then
 * sees UEFI's list in the controller and does not set take_back at all. So the look is a safety bound only: 1 s, and the
 * loader's 3 s wait for quiet covers it. 10 ms was 100 wakes/s lit; 100 ms was 10/s (savings-1218 REPORT item 14).
 */
static uint32_t hc_take_back_idle_ms = 1000;
static volatile bool hc_quiet_said;
static uint64_t hc_wr_requests, hc_wr_blocks, hc_wr_errors, hc_wr_syncs, hc_wr_refused;
static uint32_t hc_leave;                       /* ufs_native_leave=1 (a test): the list left in at the end, for the loader */
static volatile bool hc_in, hc_closed, hc_dead;
static uint32_t hc_is_in, hc_cnr_in;            /* IS and UTRLCNR when this kernel's list went in */
static uint64_t hc_requests, hc_errors, hc_bytes, hc_wait_us, hc_refused, hc_most_in_flight, hc_proofs;
static uint64_t hc_switch_in_count, hc_switch_out_count;
static uint32_t hc_in_flight;
/* where the time goes: doorbell reads while waiting, waits for a free slot, taking hc_lock, how many in flight */
static uint64_t hc_polls, hc_slot_waits, hc_slot_wait_ticks, hc_lock_ticks, hc_flight_hist[6];

/* (read afresh every time: the gate only ever goes down after it was set, and a doorbell must see that) */
static inline int
hc_gate_now(void)
{
	return *(volatile int *)&hc_gate;
}

static LCK_GRP_DECLARE(hc_lck_grp, "hakios-ufshc");
static LCK_MTX_DECLARE(hc_lock, &hc_lck_grp);

/*
 * Completion by interrupt (boot-arg ufs_native_irq, default 1 since 2026-12-12; 0 = every wait polls). While this kernel's list is in, the controller's
 * interrupt enable is UTRCE only ("a request that asked for an interrupt is done") and the SPI is on; UEFI's IE and
 * UTRIACR are saved when that is switched on and written back, with the SPI masked first, before the list goes back
 * (hc_put_back), before the loader is told this kernel is quiet (hc_watch_once) and at the end (the quiesce).
 * The interrupt bit (dw0 bit 24) is put only in the descriptors this driver builds while that is on -- never in UEFI's
 * -- and the whitelist does not look at it: it changes when a request is announced, not what it is.
 * The handler clears UTRCS, takes the slots rung and no longer in UTRLDBR, and wakes each one's waiter. Whether a
 * command is finished is always the doorbell bit alone: the interrupt only says "look", so a late, early or extra
 * interrupt costs a look. With the interrupt off, or not attached, every wait polls as it did.
 * Wait policy with it on: look at the doorbell for ufs_native_spin_us (a WFE between looks), then sleep on the slot's
 * event, a few ms at most, after which the doorbell is looked at again (a lost interrupt costs that, never a hang).
 * Every command's completion goes through hc_complete(), so reads, readv, pipelined writes, SYNCHRONIZE CACHE and the
 * proof all wait this way when armed; waiters for a free slot sleep on hc_free, which hc_give() wakes (no looking at
 * the controller at all). Polling stays only for bring-up (nothing armed yet), hc_put_back's drain, the quiesce
 * (hc_quiesce_sync) and the sleep after a disarm (below), always with IE already put back first.
 * Spin default: the logs 123031 (irq, spin 200) and 123255 (polling) ran the same 135469 commands: with the spin 55% of
 * the commands ended inside the 200 us look (74514), 45% slept (60798 woken by the interrupt, 157 by timeout), and the
 * doorbell was read 12.1 M times against 39.5 M (7.9 M + the poller's 31.6 M) when polling; average latency 1626 us
 * against 1478 us (+10%, the sleep and wake of a few hundred threads, not the spin). The small-read test of
 * 122253 (412 us a command) ended only 19 of 275 in the spin. No log has the latency by spin length, so the
 * default is cut to 50 us: past what a cache-warm small read needs, a quarter of the CPU burnt per
 * command; ufs_native_spin_us=200 gives the old value. NEEDS a device A/B (spin 50 vs 200 vs 0).
 */
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
    __attribute__((weak));
extern void gic_v3_spi_mask(uint32_t intid) __attribute__((weak));
extern void gic_v3_spi_unmask(uint32_t intid) __attribute__((weak));
#define HC_IRQ_SLEEP_US     5000                /* the longest one sleep on the interrupt lasts before the doorbell is looked at again */
static uint32_t hc_irq_want = 1;                /* boot-arg ufs_native_irq: 1 (the default) takes the interrupt, 0 polls */
static bool hc_irq_attached;                    /* the SPI is attached (masked unless armed) */
static volatile bool hc_irq_armed;              /* IE and the SPI are ours right now: descriptors carry the interrupt bit */
static bool hc_irq_disarmed_by_watch;           /* switched off to hand over to the loader (hc_watch_once): back on if it hands the list back */
static uint32_t hc_ie_save, hc_iacr_save;       /* UEFI's, while armed */
static volatile uint32_t hc_outstanding;        /* bit i: slot i was rung and its waiter has not collected it (atomic ops only) */
static volatile uint32_t hc_slot_gen[SLOTS];    /* bumped by the handler for each completion it sees: what a sleeper compares */
static uint32_t hc_spin_irq_us = 3;             /* boot-arg ufs_native_spin_us (was 200 until 2026-12-12, 50 until 2026-12-16) */
static uint32_t hc_irq_e = 1;                   /* boot-arg irq_e_ufs: 1 (default) routes the SPI to an A55, 0 leaves it where it attached */
static int hc_irq_cpu = -1;                     /* the CPU irq_e_ufs routed the SPI to, -1: none */
extern int hakios_amp_irq_cpu(void) __attribute__((weak));
extern bool gic_v3_spi_route_cpu(uint32_t intid, int cpu) __attribute__((weak));
static uint64_t hc_irqs, hc_irq_spurious, hc_irq_wakes;
static uint64_t hc_c_spin, hc_c_irq, hc_c_late, hc_c_poll;      /* completions seen: while spinning, by a wake from the interrupt, by the sleep's timeout, by the poller/polling path */
static uint64_t hc_lat_n, hc_lat_ticks, hc_lat_max;             /* ring-to-done time of every command (ticks) */

static inline uint32_t
hc_intr_bit(void)
{
	return __atomic_load_n(&hc_irq_armed, __ATOMIC_ACQUIRE) ? UTRD_INTR : 0;
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_requests,
    "reads this kernel's own UFS driver has had answered");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_errors,
    "reads of this kernel's own UFS driver that failed");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_bytes,
    "bytes this kernel's own UFS driver has read");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wait_us,
    "microseconds spent waiting for the controller, summed over the reads");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_refused,
    "commands the whitelist refused (there should never be one)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_wr_blocks, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wr_blocks,
    "blocks this kernel's own UFS driver has written (ufs_native_write=)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_wr_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wr_errors,
    "writes of this kernel's own UFS driver that failed");
SYSCTL_INT(_kern_hakios, OID_AUTO, ufs_native_wr_gate, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_gate, 0,
    "the write gate: 0 off, 1 scratch, 2 data window");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_most_in_flight, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_most_in_flight,
    "the most reads this kernel's own UFS driver has had in flight at once");

/*
 * What this file says goes to the kernel's log, and the last lines are kept: the start of a long
 * run's log does not come back to the loader (the buffer wraps), so they are said again at the
 * end, into the loader's log directly (hakios_ufs_quiesce; printf is not for that moment).
 */
#define KEPT_LINES          128                 /* (64 before the scratch writer's lines came here too) */
#define LINE_BYTES          320                 /* (the longest line, the list put back, is some 260) */
static char hc_kept[KEPT_LINES][LINE_BYTES];
static uint32_t hc_kept_count;

static void
hc_say(const char *format, ...) __printflike(1, 2);
static void
hc_say(const char *format, ...)
{
	char line[LINE_BYTES];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	strlcpy(hc_kept[hc_kept_count++ % KEPT_LINES], line, sizeof(hc_kept[0]));
}

/*
 * A line of another file kept the same way (board/ufs.c's scratch writer: its PASS or FAIL comes early in
 * the run and was lost with the start of the log, so a P2 run could not be judged from its log).
 */
void
ufshc_keep(const char *line)
{
	strlcpy(hc_kept[hc_kept_count++ % KEPT_LINES], line, sizeof(hc_kept[0]));
}

/* the same, at the end: into the loader's log only */
static void hc_say_late(const char *format, ...) __printflike(1, 2);

static void
hc_say_late(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	hakios_vsay(false, format, list);
	va_end(list);
}

/* (through mmio.h: a test of the driver puts a model of the controller behind them, which sees a doorbell's write as one) */
static inline uint32_t
hc_read(uint32_t reg)
{
	return rd(hc + reg);
}

static inline void
hc_write(uint32_t reg, uint32_t value)
{
	hakios_barrier();
	wr(hc + reg, value);
	hakios_barrier();
}

static uint64_t
hc_us_since(uint64_t start)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return ns / 1000;
}

/* ---- the whitelist: the one check every command passes before it goes into a slot ---- */

/* [lba, lba + blocks) entirely inside the window the gate allows: the one place the windows are tested */
static bool
hc_window_ok(int gate, uint64_t lba, uint64_t blocks)
{
	uint64_t first = gate == GATE_SCRATCH ? SCRATCH_FIRST_LBA : gate == GATE_DATA ? DATA_FIRST_LBA : ~0ULL;
	/* gate 1 ends at the partition's end; gate 2 stops where the scratch starts (see DATA_END_LBA) */
	uint64_t end = gate == GATE_DATA ? DATA_END_LBA : WINDOW_END_LBA;

	if (blocks == 0 || lba > WINDOW_END_LBA || blocks > WINDOW_END_LBA) {
		return false;
	}
	return first != ~0ULL && lba >= first && lba + blocks <= end;
}

/*
 * gate: 0, writes and SYNCHRONIZE CACHE are refused whatever they are; 1, 2: they pass if they
 * are exactly what this driver sends and the blocks are inside that gate's window.
 */
static const char *
hc_refusal_gate(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type, int gate)
{
	const uint8_t *cdb = upiu + 16;
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint64_t expected = (uint64_t)upiu[12] << 24 | (uint64_t)upiu[13] << 16 | (uint64_t)upiu[14] << 8 | upiu[15];
	uint8_t lun = upiu[2];
	bool is_write = cdb[0] == 0x2a;                 /* WRITE(10): the only command that may carry data to the device */

	/* the data direction: from the device, or none -- to it only for a WRITE(10) (checked below, with the gate) */
	if (dd == UTRD_DD_MASK || (dd == UTRD_DD_OUT && (!is_write || (gate != GATE_SCRATCH && gate != GATE_DATA)))) {
		return "data from host to device";
	}
	if (!any_command_type && (dw0 & UTRD_CT_MASK) != UTRD_CT_UFS) {
		return "not a UFS storage command type";
	}
	/* a SCSI command, and its flags: never W */
	if ((upiu[0] & 0x3f) != UPIU_COMMAND) {
		return "not a SCSI command (a query, task management, NOP, ...)";
	}
	if ((upiu[1] & UPIU_FLAG_WRITE) && !is_write) {
		return "the W flag";
	}
	if (upiu[4] & 0x0f) {
		return "not the SCSI command set";
	}
	/* a normal logical unit, and one reads may go to now */
	if (lun & LUN_WELL_KNOWN) {
		return "a well-known logical unit";
	}
	if (lun >= 8 || (lun_mask & (1u << lun)) == 0) {
		return "a logical unit reads do not go to now";
	}
	/* the operation */
	switch (cdb[0]) {
	case 0x2a: {    /* WRITE(10): LUN 0, FUA the only flag, whole blocks, inside the gate's window */
		uint64_t lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 | (uint64_t)cdb[4] << 8 | cdb[5];
		uint64_t blocks = (uint64_t)cdb[7] << 8 | cdb[8];

		if (gate != GATE_SCRATCH && gate != GATE_DATA) {
			return "a write while the write gate is off";
		}
		if (lun != 0) {
			return "a write to a unit other than LUN 0";
		}
		if (dd != UTRD_DD_OUT || (upiu[1] & (UPIU_FLAG_WRITE | UPIU_FLAG_READ)) != UPIU_FLAG_WRITE) {
			return "a write without data to the device (or with the R flag)";
		}
		if ((cdb[1] & ~0x08) != 0 || cdb[6] != 0 || cdb[9] != 0) {
			return "a write with a flag other than FUA (protection, group, control)";
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a write whose length is not what the UPIU expects";
		}
		if (!hc_window_ok(gate, lba, blocks)) {
			return "a write that is not entirely inside the window";
		}
		return NULL;
	}
	case 0x35:      /* SYNCHRONIZE CACHE(10) of the whole of LUN 0: no block, no IMMED, no SYNC_NV */
		if (gate != GATE_SCRATCH && gate != GATE_DATA) {
			return "SYNCHRONIZE CACHE while the write gate is off";
		}
		if (lun != 0) {
			return "SYNCHRONIZE CACHE of a unit other than LUN 0";
		}
		if (dd != UTRD_DD_NONE || expected != 0 || (upiu[1] & (UPIU_FLAG_WRITE | UPIU_FLAG_READ)) != 0) {
			return "SYNCHRONIZE CACHE with data";
		}
		for (int i = 1; i < 10; i++) {
			if (cdb[i] != 0) {
				return "SYNCHRONIZE CACHE of other than the whole unit, or with a flag";
			}
		}
		return NULL;
	case 0x28:      /* READ(10) */
	case 0x88: {    /* READ(16) */
		uint64_t blocks = cdb[0] == 0x28 ? ((uint64_t)cdb[7] << 8 | cdb[8]) :
		    ((uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13]);

		if (dd != UTRD_DD_IN || (upiu[1] & UPIU_FLAG_READ) == 0) {
			return "a read without data from the device";
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a read whose length is not what the UPIU expects";
		}
		return NULL;
	}
	case 0x00:      /* TEST UNIT READY */
		return dd == UTRD_DD_NONE && expected == 0 && (upiu[1] & UPIU_FLAG_READ) == 0 ? NULL :
		       "TEST UNIT READY with data";
	case 0x03:      /* REQUEST SENSE */
	case 0x12:      /* INQUIRY */
	case 0x25:      /* READ CAPACITY(10) */
		return NULL;
	case 0x9e:      /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
		return (cdb[1] & 0x1f) == 0x10 ? NULL : "a SERVICE ACTION IN other than READ CAPACITY(16)";
	default:
		return "a SCSI operation not on the list";
	}
}

/* the read-only whitelist (what UEFI's slot 0 is held to, and what the tests of this check use) */
static const char *
hc_refusal(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type)
{
	return hc_refusal_gate(upiu, dw0, lun_mask, any_command_type, GATE_OFF);
}

static bool
ufshc_permitted(const uint8_t *upiu, uint32_t dw0)
{
	const char *why = hc_refusal_gate(upiu, dw0, hc_lun_mask, false, hc_gate_now());

	if (why == NULL) {
		return true;
	}
	hc_refused++;
	hc_say("ufs: native: REFUSED (%s): UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x, "
	    "descriptor %08x; it goes into no slot\n", why, upiu[0], upiu[1], upiu[2], upiu[3], upiu[16], upiu[17], upiu[18],
	    upiu[19], upiu[20], upiu[21], upiu[22], upiu[23], upiu[24], upiu[25], dw0);
	return false;
}

static void
hc_make_read(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;            /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = 0x28;                     /* READ(10) */
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN | hc_intr_bit();   /* the interrupt bit only with ufs_native_irq on and armed; no inline encryption */
}

static void
hc_make_write(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks, bool fua)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_WRITE;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = 0x2a;                     /* WRITE(10) */
	c->upiu[17] = fua ? 0x08 : 0;
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_OUT | hc_intr_bit();
}

static void
hc_make_sync(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x35;                     /* SYNCHRONIZE CACHE(10), LBA 0, 0 blocks: the whole unit */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE | hc_intr_bit();
}

static void
hc_make_tur(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x00;                     /* TEST UNIT READY */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE | hc_intr_bit();
}

/*
 * The write side of the whitelist, tried on made-up commands: each says whether it must pass, with
 * which gate, and with which units open to reads (0xff: the unit rule alone must refuse it).
 */
static bool
hc_write_case(bool pass, const char *what, const struct hc_cmd *c, uint32_t mask, int gate)
{
	bool passed = hc_refusal_gate(c->upiu, c->dw0, mask, false, gate) == NULL;

	if (passed != pass) {
		hc_say("ufs: native: the write whitelist %s %s (gate %d)\n", passed ? "LETS THROUGH" : "refuses", what, gate);
	}
	return passed == pass;
}

static bool
hc_write_selftest(void)
{
	static const uint64_t D = DATA_FIRST_LBA, E = WINDOW_END_LBA, S = SCRATCH_FIRST_LBA;
	struct hc_cmd c, m;
	bool right = true;
	unsigned n = 0;

#define WC(pass, what, cmd, mask, gate) do { n++; right &= hc_write_case(pass, what, cmd, mask, gate); } while (0)
	/* inside the windows, with the right gate */
	hc_make_write(&c, 0, 1, (uint32_t)D, 1, false);
	WC(true, "the data window's first block", &c, 1, GATE_DATA);
	WC(false, "the data window's first block with the gate off", &c, 1, GATE_OFF);
	WC(false, "the data window's first block, gate scratch", &c, 1, GATE_SCRATCH);
	WC(false, "a write with gate 3", &c, 1, 3);
	hc_make_write(&c, 0, 1, (uint32_t)(E - 1), 1, true);
	WC(false, "the last block of darwin (the scratch's) with FUA, gate data", &c, 1, GATE_DATA);
	WC(true, "the last block, with FUA, gate scratch", &c, 1, GATE_SCRATCH);
	hc_make_write(&c, 0, 1, (uint32_t)D, 256, false);
	WC(true, "1 MiB at the window's start", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(S - 256), 256, false);
	WC(true, "the data volume's last 1 MiB (ends at the scratch's start)", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(E - 16384), 16384, false);
	WC(true, "exactly the scratch", &c, 1, GATE_SCRATCH);
	hc_make_write(&c, 0, 1, (uint32_t)S, 1, false);
	WC(true, "the scratch's first block", &c, 1, GATE_SCRATCH);
	/* the edges */
	hc_make_write(&c, 0, 1, (uint32_t)(D - 1), 1, false);
	WC(false, "one block before the data window", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)E, 1, false);
	WC(false, "one block after the data window", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(D - 1), 2, false);
	WC(false, "two blocks across the data window's start", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(E - 1), 2, false);
	WC(false, "two blocks across the data window's end", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(S - 1), 1, false);
	WC(false, "one block before the scratch", &c, 1, GATE_SCRATCH);
	WC(true, "the block before the scratch is in the data volume", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)S, 1, false);
	WC(false, "the scratch's first block, gate data", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)(S - 1), 2, false);
	WC(false, "across the scratch's start", &c, 1, GATE_SCRATCH);
	WC(false, "across the scratch's start, gate data", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)DARWIN_FIRST_LBA, 1, false);
	WC(false, "the partition's first block", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, 0, 1, false);
	WC(false, "block 0 of the unit (the GPT's protective MBR)", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, 1, 1, false);
	WC(false, "block 1 of the unit (the GPT's header)", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, 0xffffffffu, 2, false);
	WC(false, "a range that wraps round 2^32", &c, 1, GATE_DATA);
	hc_make_write(&c, 0, 1, (uint32_t)D, 0, false);
	WC(false, "no block", &c, 1, GATE_DATA);
	/* the command's other fields */
	hc_make_write(&c, 0, 1, (uint32_t)D, 1, false);
	m = c; m.dw0 = UTRD_CT_UFS | UTRD_DD_IN;
	WC(false, "WRITE(10) with data direction IN", &m, 1, GATE_DATA);
	m = c; m.dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
	WC(false, "WRITE(10) with no data direction", &m, 1, GATE_DATA);
	m = c; m.dw0 = UTRD_CT_UFS | UTRD_DD_MASK;
	WC(false, "WRITE(10) with data direction 3", &m, 1, GATE_DATA);
	m = c; m.upiu[1] = 0;
	WC(false, "WRITE(10) without the W flag", &m, 1, GATE_DATA);
	m = c; m.upiu[1] = UPIU_FLAG_WRITE | UPIU_FLAG_READ;
	WC(false, "WRITE(10) with W and R", &m, 1, GATE_DATA);
	m = c; m.upiu[17] = 0x80;
	WC(false, "WRITE(10) with WRPROTECT bits", &m, 1, GATE_DATA);
	m = c; m.upiu[17] = 0x10;
	WC(false, "WRITE(10) with DPO", &m, 1, GATE_DATA);
	m = c; m.upiu[22] = 1;
	WC(false, "WRITE(10) with a group number", &m, 1, GATE_DATA);
	m = c; m.upiu[25] = 0x04;
	WC(false, "WRITE(10) with a control byte", &m, 1, GATE_DATA);
	m = c; m.upiu[15] = 0xff;
	WC(false, "WRITE(10) whose UPIU expects another length", &m, 1, GATE_DATA);
	m = c; m.upiu[16] = 0x8a;
	WC(false, "WRITE(16)", &m, 1, GATE_DATA);
	m = c; m.upiu[16] = 0x2e;
	WC(false, "WRITE AND VERIFY(10)", &m, 1, GATE_DATA);
	m = c; m.upiu[16] = 0x42;
	WC(false, "UNMAP", &m, 1, GATE_DATA);
	m = c; m.upiu[16] = 0x3b;
	WC(false, "WRITE BUFFER", &m, 1, GATE_DATA);
	m = c; m.upiu[0] = 0x16;
	WC(false, "a query dressed as a write", &m, 1, GATE_DATA);
	m = c; m.upiu[4] = 1;
	WC(false, "a write of another command set", &m, 1, GATE_DATA);
	/* the units */
	{
		static const uint8_t units[] = { 1, 2, 7, 0xc4, 0xb0, 0xd0, 0x81 };

		for (unsigned i = 0; i < sizeof(units); i++) {
			m = c; m.upiu[2] = units[i];
			WC(false, "WRITE(10) of a unit other than LUN 0 (RPMB, BOOT, device, REPORT LUNS, LUN 1..)", &m, 0xff, GATE_DATA);
		}
	}
	m = c;
	WC(false, "WRITE(10) of LUN 0 while reads do not go to LUN 0", &m, 0, GATE_DATA);
	/* SYNCHRONIZE CACHE */
	hc_make_sync(&c, 0, 1);
	WC(true, "SYNCHRONIZE CACHE of LUN 0, gate data", &c, 1, GATE_DATA);
	WC(true, "SYNCHRONIZE CACHE of LUN 0, gate scratch", &c, 1, GATE_SCRATCH);
	WC(false, "SYNCHRONIZE CACHE of LUN 0, gate off", &c, 1, GATE_OFF);
	{
		static const uint8_t units[] = { 1, 3, 0xc4, 0xb0, 0xd0, 0x81 };

		for (unsigned i = 0; i < sizeof(units); i++) {
			m = c; m.upiu[2] = units[i];
			WC(false, "SYNCHRONIZE CACHE of a unit other than LUN 0", &m, 0xff, GATE_DATA);
		}
	}
	m = c; m.upiu[17] = 0x02;
	WC(false, "SYNCHRONIZE CACHE with IMMED", &m, 1, GATE_DATA);
	m = c; m.upiu[17] = 0x04;
	WC(false, "SYNCHRONIZE CACHE with SYNC_NV", &m, 1, GATE_DATA);
	m = c; m.upiu[21] = 1;
	WC(false, "SYNCHRONIZE CACHE from a block", &m, 1, GATE_DATA);
	m = c; m.upiu[24] = 1;
	WC(false, "SYNCHRONIZE CACHE of a number of blocks", &m, 1, GATE_DATA);
	m = c; m.dw0 = UTRD_CT_UFS | UTRD_DD_OUT; m.upiu[1] = UPIU_FLAG_WRITE;
	WC(false, "SYNCHRONIZE CACHE with data to the device", &m, 1, GATE_DATA);
	/* what this file makes for reads stays a read whatever the gate is */
	hc_make_read(&c, 0, 1, (uint32_t)D, 1);
	WC(true, "a read in the window", &c, 1, GATE_DATA);
	WC(true, "a read with the gate off", &c, 1, GATE_OFF);
#undef WC
	hc_say("ufs: native: the write whitelist is %s, tried on %u commands made up and never sent\n",
	    right ? "as it should be" : "WRONG", n);
	return right;
}

/*
 * The whitelist tried on commands made up here and never sent: those that must be refused,
 * and those that must pass. Pure bytes; nothing touches the controller.
 */
static bool
hc_whitelist_selftest(void)
{
	static const struct {
		uint8_t type, flags, lun, op, cdb1;
		uint16_t blocks;                /* the CDB's length (READ(10)/(16)) */
		uint32_t expected;              /* the UPIU's */
		uint32_t dd;
		bool pass;
		const char *what;
	} cases[] = {
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, true, "READ(10) of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x88, 0, 1, 4096, UTRD_DD_IN, true, "READ(16) of LUN 0" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_NONE, true, "TEST UNIT READY of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x25, 0, 0, 8, UTRD_DD_IN, true, "READ CAPACITY(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x2a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x8a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(16)" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x2a, 0, 1, 4096, UTRD_DD_IN, false, "WRITE(10) dressed as a read" },
		{ UPIU_COMMAND, 0, 0, 0x2a, 0, 0, 0, UTRD_DD_NONE, false, "WRITE(10) with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x42, 0, 0, 24, UTRD_DD_OUT, false, "UNMAP" },
		{ UPIU_COMMAND, 0, 0, 0x42, 0, 0, 0, UTRD_DD_NONE, false, "UNMAP with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_OUT, false, "READ(10) with data host to device" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_MASK, false, "READ(10) with direction 3" },
		{ UPIU_COMMAND, UPIU_FLAG_READ | UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with only the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 8192, UTRD_DD_IN, false, "READ(10) of a length other than expected" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xc4, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the RPMB unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xb0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the BOOT unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xd0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the device unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0x81, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of REPORT LUNS" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 3, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of LUN 3 (not allowed now)" },
		{ UPIU_COMMAND, 0, 0, 0x04, 0, 0, 0, UTRD_DD_NONE, false, "FORMAT UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x1b, 0, 0, 0, UTRD_DD_NONE, false, "START STOP UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x35, 0, 0, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x3b, 0, 0, 4096, UTRD_DD_OUT, false, "WRITE BUFFER" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0xb5, 0, 0, 512, UTRD_DD_OUT, false, "SECURITY PROTOCOL OUT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0xa2, 0, 0, 512, UTRD_DD_IN, false, "SECURITY PROTOCOL IN" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x15, 0, 0, 24, UTRD_DD_OUT, false, "MODE SELECT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x9e, 0x11, 0, 32, UTRD_DD_IN, false, "SERVICE ACTION IN 0x11" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_IN, false, "TEST UNIT READY with data in" },
		{ 0x16, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "a QUERY REQUEST" },
		{ 0x04, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "TASK MANAGEMENT" },
		{ 0x00, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "NOP OUT" },
	};
	bool right = true;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t upiu[32] = { 0 };
		bool passed;

		upiu[0] = cases[i].type;
		upiu[1] = cases[i].flags;
		upiu[2] = cases[i].lun;
		upiu[12] = (uint8_t)(cases[i].expected >> 24);
		upiu[13] = (uint8_t)(cases[i].expected >> 16);
		upiu[14] = (uint8_t)(cases[i].expected >> 8);
		upiu[15] = (uint8_t)cases[i].expected;
		upiu[16] = cases[i].op;
		upiu[17] = cases[i].cdb1;
		if (cases[i].op == 0x88) {
			upiu[16 + 12] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 13] = (uint8_t)cases[i].blocks;
		} else {
			upiu[16 + 7] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 8] = (uint8_t)cases[i].blocks;
		}
		passed = hc_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 1u << 0, false) == NULL;
		if (passed != cases[i].pass) {
			hc_say("ufs: native: the whitelist %s %s\n", passed ? "LETS THROUGH" : "refuses", cases[i].what);
			right = false;
		}
	}
	/* and what this file makes */
	{
		struct hc_cmd c;

		hc_make_read(&c, 0, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
		hc_make_read(&c, 2, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) != NULL;
		hc_make_tur(&c, 0, 0);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
	}
	/* (the verdict first: a line is kept to 207 characters, and the list after it is long) */
	hc_say("ufs: native: the whitelist is %s, tried on %u commands made up and never sent\n", right ? "as it should be" : "WRONG",
	    (unsigned)(sizeof(cases) / sizeof(cases[0])) + 3);
	if (!hc_write_selftest()) {
		right = false;
	}
	if (!right) {
		/* a whitelist that is not as it should be: no write goes out of this driver, now or later */
		hc_gate_dead = true;
		hc_gate = GATE_OFF;
	}
	hc_say("ufs: native:   pass: READ(10/16), TEST UNIT READY, READ CAPACITY of LUN 0; refused: WRITE(10/16), UNMAP, a READ "
	    "with data to the device or the W flag, the RPMB/BOOT/device/REPORT LUNS units, LUN 3\n");
	hc_say("ufs: native:   refused too: FORMAT, START STOP, SYNCHRONIZE CACHE (with the write gate off), WRITE BUFFER, SECURITY PROTOCOL, MODE SELECT, "
	    "query, task management, NOP\n");
	return right;
}

/* ---- one command in one slot ---- */

static void
hc_put(volatile uint32_t *to, const void *from, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes / 4; i++) {
		uint32_t w;

		memcpy(&w, (const uint8_t *)from + 4 * i, 4);
		to[i] = w;
	}
}

/*
 * Into the slot: the command UPIU, an empty response, the PRD table for bytes of the slot's
 * buffer, the descriptor -- only a command the whitelist passes, and only if what the slot then
 * holds is the same and passes again.
 */
static int
hc_place(struct hc_slot *s, const struct hc_cmd *c, uint32_t bytes)
{
	uint32_t n = 0, back[8];

	if (!ufshc_permitted(c->upiu, c->dw0)) {
		return EPERM;
	}
	hc_put(s->ucd, c->upiu, sizeof(c->upiu));
	for (uint32_t i = sizeof(c->upiu) / 4; i < UCD_PRDT / 4; i++) {
		s->ucd[i] = 0;
	}
	for (uint32_t at = 0; at < bytes; at += PRD_MAX, n++) {
		volatile uint32_t *prd = s->ucd + (UCD_PRDT + 16 * n) / 4;
		uint64_t pa = s->data_pa + at;
		uint32_t len = bytes - at < PRD_MAX ? bytes - at : PRD_MAX;

		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1;
	}
	s->utrd[0] = c->dw0;
	s->utrd[1] = 0;
	s->utrd[2] = OCS_INVALID;
	s->utrd[3] = 0;
	s->utrd[4] = (uint32_t)s->ucd_pa;
	s->utrd[5] = (uint32_t)(s->ucd_pa >> 32);
	s->utrd[6] = ((UCD_RESPONSE / 4) << 16) | (UCD_RESPONSE / 4);   /* response: offset, length in dwords */
	s->utrd[7] = ((UCD_PRDT / 4) << 16) | n;                        /* PRD table: offset in dwords, entries */
	hakios_barrier();
	for (int i = 0; i < 8; i++) {
		back[i] = s->ucd[i];
	}
	if (memcmp(back, c->upiu, sizeof(back)) != 0 || s->utrd[0] != c->dw0 ||
	    !ufshc_permitted((const uint8_t *)back, s->utrd[0])) {
		hc_say("ufs: native: slot %u does not hold what was put in it: not rung\n", s->number);
		hc_refused++;
		return EPERM;
	}
	return 0;
}

/*
 * What the slot holds RIGHT NOW (the command UPIU and the descriptor's first word, read from the
 * memory the controller reads), through the whitelist with the gate as it is now: the last look,
 * with interrupts off, before the doorbell. For a slot rung while the loader is taking the
 * controller back (only the synchronize that hands the cache over), nothing but a SYNCHRONIZE
 * CACHE passes. No printing (interrupts are off): the caller says it.
 */
static bool
hc_slot_still_permitted(const struct hc_slot *s, bool after_take_back)
{
	uint32_t w[8], dw0;
	uint8_t upiu[32];

	for (int i = 0; i < 8; i++) {
		w[i] = s->ucd[i];
	}
	dw0 = s->utrd[0];
	memcpy(upiu, w, sizeof(upiu));
	if (hc_refusal_gate(upiu, dw0, hc_lun_mask, false, hc_gate_now()) != NULL) {
		return false;
	}
	return !after_take_back || upiu[16] == 0x35;
}

/*
 * The doorbell: only while this kernel's list is the one in, running, and the loader not taking it back
 * (after_take_back: the synchronize the loader waits for is the one exception, and only while
 * take_back is 1: the loader sets 2 once it stops waiting for quiet, 3 s, and then swaps the list
 * 50 ms later -- a SYNCHRONIZE rung after that could land in UEFI's list), and the slot
 * still holding a command the whitelist passes, window and all.
 */
static int
hc_ring(struct hc_slot *s, bool after_take_back)
{
	uint32_t bit = 1u << s->number;
	boolean_t istate;
	bool ok, changed = false;

	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	ok = hc_in && (hc_proven || s->number == SLOT_PROOF) && !hc_closed && !hc_dead &&
	    (*hc_loader.take_back == 0 || (after_take_back && *hc_loader.take_back == 1)) &&
	    hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1) != 0 && (hc_read(UFSHC_UTRLDBR) & bit) == 0;
	if (ok) {
		/*
		 * The interrupt bit follows the state at the doorbell, not at the time the descriptor was built: a command made
		 * before the interrupt was armed (or after a hand-over took it off) would otherwise complete with no interrupt
		 * and cost its waiter the 5 ms sleep. The whitelist ignores this bit (it checks only type and direction).
		 */
		uint32_t d0 = s->utrd[0];

		d0 = hc_irq_armed ? (d0 | UTRD_INTR) : (d0 & ~UTRD_INTR);
		if (d0 != s->utrd[0]) {
			s->utrd[0] = d0;
			hakios_barrier();
		}
	}
	if (ok && !hc_slot_still_permitted(s, after_take_back)) {
		ok = false;
		changed = true;
		hc_refused++;
	}
	if (ok) {
		/* (marked before the doorbell: the interrupt handler only wakes slots that are marked and no longer in UTRLDBR) */
		__atomic_fetch_or(&hc_outstanding, bit, __ATOMIC_SEQ_CST);
		hc_write(UFSHC_UTRLDBR, bit);
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	if (changed) {
		hc_say("ufs: native: slot %u no longer holds a command the whitelist passes (gate %d): not rung\n", s->number,
		    hc_gate_now());
		return EPERM;
	}
	return ok ? 0 : ENXIO;
}

/*
 * ufs_native_hang=N (a test of the loader's side): once N reads are done, the thread that has just
 * rung a doorbell stops the kernel -- every processor spinning with interrupts off, this one
 * included -- with reads in flight and this kernel's list in. The heartbeat stops, and the
 * loader (or the watchdog) must take it from there.
 */
extern unsigned int cpu_broadcast_xcall(uint32_t *synch, boolean_t self_xcall, void (*func)(void *), void *parm);
static uint32_t hc_hang_after;
static volatile uint32_t hc_hanging;

static void
hc_spin_forever(__unused void *parm)
{
	(void)ml_set_interrupts_enabled(FALSE);
	for (;;) {
		__builtin_arm_yield();
	}
}

static void
hc_hang(uint32_t slot)
{
	static int parm;

	/* (into the loader's log directly as well: a hung kernel's own log never comes back to it) */
	hc_say_late("ufs: native: ufs_native_hang=%u: the kernel stops HERE, every processor spinning with interrupts "
	    "off; slot %u just rung, doorbell %08x, %u reads in flight, this kernel's list in\n", hc_hang_after, slot,
	    hc_read(UFSHC_UTRLDBR), hc_in_flight);
	cpu_broadcast_xcall(NULL, TRUE, hc_spin_forever, &parm);
}

/* Nothing more is sent from here on; whoever waits for a slot is told. */
static void
hc_off(void)
{
	hc_dead = true;
	lck_mtx_lock(&hc_lock);
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/* ---- completion by interrupt (ufs_native_irq, default 1): arming, the handler, the sleep ---- */

/*
 * IE = UTRCE only, UTRIACR = 0 (no aggregation: every completion interrupts at once), UTRCS cleared, the SPI on --
 * after UEFI's IE and UTRIACR were saved. Called with hc_lock held and interrupts off, this kernel's list in and
 * nothing in flight (ufshc_switch_in, hc_watch_once).
 */
static void
hc_irq_arm(void)
{
	if (hc_irq_want != 1 || !hc_irq_attached || hc_irq_armed || gic_v3_spi_unmask == NULL) {
		return;
	}
	hc_ie_save = hc_read(UFSHC_IE);
	hc_iacr_save = hc_read(UFSHC_UTRIACR);
	hc_write(UFSHC_IS, IS_UTRCS);
	if (hc_iacr_save != 0) {
		hc_write(UFSHC_UTRIACR, 0);
	}
	hc_write(UFSHC_IE, IE_UTRCE);
	__atomic_store_n(&hc_outstanding, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&hc_irq_armed, true, __ATOMIC_SEQ_CST);
	gic_v3_spi_unmask(UFS_SPI_INTID);
}

/*
 * The other way: the SPI masked FIRST, then UEFI's IE and UTRIACR written back, and UTRCS cleared unless UEFI had it set.
 * No locks, no printing, safe with interrupts off (the put-back, the quiesce); safe to call twice (only the first acts).
 * Every way the controller leaves this kernel goes through here: hc_put_back (switch-out, the undo, the end), the
 * watcher's hand-over (before it says quiet), and hakios_ufs_quiesce.
 */
static void
hc_irq_disarm(void)
{
	if (!__atomic_exchange_n(&hc_irq_armed, false, __ATOMIC_SEQ_CST)) {
		return;
	}
	if (gic_v3_spi_mask != NULL) {
		gic_v3_spi_mask(UFS_SPI_INTID);
	}
	hc_write(UFSHC_IE, hc_ie_save);
	if (hc_read(UFSHC_UTRIACR) != hc_iacr_save) {
		hc_write(UFSHC_UTRIACR, hc_iacr_save);
	}
	if ((hc_is_in & IS_UTRCS) == 0) {
		hc_write(UFSHC_IS, IS_UTRCS);
	}
}

/*
 * The controller's interrupt (interrupt context, interrupts off, level-triggered). Not armed: not ours to take --
 * the SPI is masked again and nothing else touched. Armed: UTRCS cleared (before the doorbell is read, so a
 * completion after the read raises it again), and each slot that was rung, is still marked, and is no longer in
 * UTRLDBR gets its generation bumped and its sleeper woken. Nothing is cleared here but UTRCS: the waiter that
 * collects a slot unmarks it, so a second interrupt before it ran only wakes it twice.
 */
static void
hc_irq_handler(__unused void *context, uint32_t intid)
{
	uint32_t is, done;

	if (!__atomic_load_n(&hc_irq_armed, __ATOMIC_ACQUIRE)) {
		if (gic_v3_spi_mask != NULL) {
			gic_v3_spi_mask(intid);
		}
		__atomic_add_fetch(&hc_irq_spurious, 1, __ATOMIC_RELAXED);
		return;
	}
	is = hc_read(UFSHC_IS);
	if (is & IS_UTRCS) {
		hc_write(UFSHC_IS, IS_UTRCS);
	}
	__atomic_add_fetch(&hc_irqs, 1, __ATOMIC_RELAXED);
	done = __atomic_load_n(&hc_outstanding, __ATOMIC_ACQUIRE) & ~hc_read(UFSHC_UTRLDBR);
	if (done == 0) {
		__atomic_add_fetch(&hc_irq_spurious, 1, __ATOMIC_RELAXED);
	}
	for (; done != 0; done &= done - 1) {
		uint32_t n = (uint32_t)__builtin_ctz(done);

		__atomic_add_fetch(&hc_slot_gen[n], 1, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&hc_slot_gen[n]);
		__atomic_add_fetch(&hc_irq_wakes, 1, __ATOMIC_RELAXED);
	}
}

/* a pause between two looks at the doorbell: WFE (the interrupt, or the tick, ends it) */
static inline void
hc_wfe(void)
{
#ifdef __aarch64__
	__asm__ volatile ("wfe" ::: "memory");
#else
	__builtin_arm_yield();
#endif
}

/*
 * One sleep of a slot's waiter on its event (5 ms at most). The generation is read before the wait is declared and the
 * doorbell after, so a completion at any point either shows in one of them or finds the waiter on the event.
 * Returns true if the handler bumped the generation (the interrupt woke it).
 */
static bool
hc_irq_sleep(uint32_t n)
{
	uint32_t seen = __atomic_load_n(&hc_slot_gen[n], __ATOMIC_ACQUIRE);

#ifdef __aarch64__
	/* disarmed meanwhile (hand-over, switch-out): no interrupt will come, so look again after 200 us, not 5 ms */
	assert_wait_timeout((event_t)&hc_slot_gen[n], THREAD_UNINT, hc_irq_armed ? HC_IRQ_SLEEP_US : 200, NSEC_PER_USEC);
	if (__atomic_load_n(&hc_slot_gen[n], __ATOMIC_ACQUIRE) != seen || (hc_read(UFSHC_UTRLDBR) & (1u << n)) == 0) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
#else
	IOSleep(1);                             /* (host tests: no interrupt is ever armed) */
#endif
	return __atomic_load_n(&hc_slot_gen[n], __ATOMIC_ACQUIRE) != seen;
}

/*
 * Waiting for the controller. Without ufs_native_irq=1 its interrupt stays off (UEFI's setting), so completions are seen
 * by reading UTRLDBR. A waiter looks at its own bit for a short while (hc_spin_us: a small read
 * is done by then), then sleeps; one poller thread looks for all who sleep and wakes each whose
 * slot is done. So the processors are not all taken by threads spinning on the doorbell, which
 * kept others -- one woken because the volume's lock came free, say -- from running.
 */
static volatile uint32_t hc_waiting;            /* slots whose waiters sleep (hc_lock) */
static uint32_t hc_done;                        /* slots the poller has seen done, not yet collected (hc_lock) */
static bool hc_poller_asleep;
static uint32_t hc_spin_us = 40;                /* boot-arg ufs_native_spin */
static uint64_t hc_sleeps, hc_poller_polls, hc_poller_rounds;

static void
hc_poller(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint32_t waiting, db, done;

		lck_mtx_lock(&hc_lock);
		while (hc_waiting == 0) {
			hc_poller_asleep = true;
			msleep((void *)&hc_waiting, &hc_lock, PRIBIO, "ufshc-poll", NULL);
		}
		hc_poller_asleep = false;
		waiting = hc_waiting;
		lck_mtx_unlock(&hc_lock);
		hc_poller_rounds++;
		/* until one of them is done, or another waiter comes */
		while (((db = hc_read(UFSHC_UTRLDBR)) & waiting) == waiting && hc_waiting == waiting) {
			hc_poller_polls++;
			__builtin_arm_yield();
		}
		done = waiting & ~db;
		if (done != 0) {
			lck_mtx_lock(&hc_lock);
			hc_done |= done;
			hc_waiting &= ~done;
			for (uint32_t m = done; m != 0; m &= m - 1) {
				wakeup(&hc_slots[__builtin_ctz(m)]);
			}
			lck_mtx_unlock(&hc_lock);
		}
	}
}

/* Until the controller is done with the slot's command; then whether it went well. */
static int
hc_complete(struct hc_slot *s, const char *what, bool tur)
{
	uint64_t started = mach_absolute_time(), us, took;
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	uint32_t ocs, bit = 1u << s->number;

	uint64_t polls = 1;

	if (hc_irq_armed) {
		/*
		 * By interrupt: look at the doorbell for hc_spin_irq_us (WFE between looks), then sleep on the slot's event. A
		 * wait that sleeps looks again after 5 ms whatever happened (a lost interrupt costs that, never a hang);
		 * the doorbell bit alone says done.
		 */
		bool slept = false, woken = false;

		while (hc_read(UFSHC_UTRLDBR) & bit) {
			us = hc_us_since(started);
			polls++;
			if (us < hc_spin_irq_us) {
				hc_wfe();
				continue;
			}
			if (us > TIMEOUT_MS * 1000ULL) {
				hc_say("ufs: native: slot %u (%s) not done in %u s (doorbell %08x, IS %08x, HCS %08x): "
				    "this path is off from now on\n", s->number, what, TIMEOUT_MS / 1000, hc_read(UFSHC_UTRLDBR),
				    hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
				hc_off();
				return ETIMEDOUT;
			}
			slept = true;
			woken = hc_irq_sleep(s->number);
			os_atomic_inc(&hc_sleeps, relaxed);
		}
		__atomic_fetch_and(&hc_outstanding, ~bit, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(!slept ? &hc_c_spin : woken ? &hc_c_irq : &hc_c_late, 1, __ATOMIC_RELAXED);
	} else {
		while ((hc_read(UFSHC_UTRLDBR) & bit) && hc_us_since(started) < hc_spin_us) {
			polls++;
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLDBR) & bit) {
			struct timespec second = { 1, 0 };

			lck_mtx_lock(&hc_lock);
			hc_sleeps++;
			hc_waiting |= bit;
			if (hc_poller_asleep) {
				wakeup((void *)&hc_waiting);
			}
			while ((hc_done & bit) == 0) {
				(void)msleep(s, &hc_lock, PRIBIO, "ufshc-io", &second);
				us = hc_us_since(started);
				if ((hc_done & bit) == 0 && us > TIMEOUT_MS * 1000ULL) {
					hc_waiting &= ~bit;
					lck_mtx_unlock(&hc_lock);
					hc_say("ufs: native: slot %u (%s) not done in %u s (doorbell %08x, IS %08x, HCS %08x): "
					    "this path is off from now on\n", s->number, what, TIMEOUT_MS / 1000, hc_read(UFSHC_UTRLDBR),
					    hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
					hc_off();
					return ETIMEDOUT;
				}
			}
			hc_done &= ~bit;
			lck_mtx_unlock(&hc_lock);
		}
		__atomic_fetch_and(&hc_outstanding, ~bit, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&hc_c_poll, 1, __ATOMIC_RELAXED);
	}
	took = mach_absolute_time() - started;
	__atomic_add_fetch(&hc_lat_n, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&hc_lat_ticks, took, __ATOMIC_RELAXED);
	for (uint64_t m = __atomic_load_n(&hc_lat_max, __ATOMIC_RELAXED);
	    took > m && !__atomic_compare_exchange_n(&hc_lat_max, &m, took, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {
	}
	hakios_barrier();
	os_atomic_add(&hc_polls, polls, relaxed);
	if (!tur) {
		os_atomic_add(&hc_wait_us, hc_us_since(started), relaxed);
	}
	ocs = s->utrd[2] & 0xff;
	if (ocs != OCS_SUCCESS || (r[0] & 0x3f) != UPIU_RESPONSE || r[3] != s->number || r[6] != 0 ||
	    (r[7] != 0 && !(tur && r[7] == 0x02))) {
		/* sense data follows the 32 bytes of the header: its length (2), then the fixed format */
		s->status = ocs == OCS_SUCCESS ? r[7] : 0xff;
		s->sense_key = ocs == OCS_SUCCESS && r[7] == 0x02 ? r[34 + 2] & 0x0f : 0;
		hc_say("ufs: native: slot %u (%s): OCS %x, response %02x tag %02x, response %02x status %02x, "
		    "sense key %x asc %02x ascq %02x\n", s->number, what, ocs, r[0], r[3], r[6], r[7],
		    r[34 + 2] & 0x0f, r[34 + 12], r[34 + 13]);
		if (!tur) {
			os_atomic_inc(&hc_errors, relaxed);
		}
		return EIO;
	}
	/* a good status, and the device moved fewer bytes than were asked for (or more): the rest of the buffer is the last
	 * read's, not this one's -- the response's underflow and overflow flags, and its residual count */
	if (!tur && ((r[1] & (UPIU_FLAG_UNDERFLOW | UPIU_FLAG_OVERFLOW)) != 0 || (r[12] | r[13] | r[14] | r[15]) != 0)) {
		hc_say("ufs: native: slot %u (%s): the device moved %s bytes than asked for (flags %02x, residual %u): not taken\n",
		    s->number, what, (r[1] & UPIU_FLAG_OVERFLOW) ? "more" : "fewer", r[1],
		    (uint32_t)r[12] << 24 | (uint32_t)r[13] << 16 | (uint32_t)r[14] << 8 | r[15]);
		os_atomic_inc(&hc_errors, relaxed);
		return EIO;
	}
	return 0;
}

static struct hc_slot *
hc_take(bool wait)
{
	struct hc_slot *s = NULL;
	uint64_t t0 = mach_absolute_time();

	lck_mtx_lock(&hc_lock);
	hc_lock_ticks += mach_absolute_time() - t0;
	if (hc_free == 0 && wait && !hc_dead && hc_in) {
		uint64_t w0 = mach_absolute_time();

		hc_slot_waits++;
		while (hc_free == 0 && wait && !hc_dead && hc_in) {
			msleep(&hc_free, &hc_lock, PRIBIO, "ufshc", NULL);
		}
		hc_slot_wait_ticks += mach_absolute_time() - w0;
	}
	if (hc_free != 0 && hc_in && !hc_dead) {
		uint32_t i = (uint32_t)__builtin_ctz(hc_free), f;

		hc_free &= ~(1u << i);
		s = &hc_slots[i];
		f = ++hc_in_flight;
		if (f > hc_most_in_flight) {
			hc_most_in_flight = f;
		}
		hc_flight_hist[f <= 1 ? 0 : f <= 2 ? 1 : f <= 4 ? 2 : f <= 8 ? 3 : f <= 16 ? 4 : 5]++;
	}
	lck_mtx_unlock(&hc_lock);
	return s;
}

static void
hc_give(struct hc_slot *s)
{
	uint32_t bit = 1u << (s - hc_slots);

	lck_mtx_lock(&hc_lock);
	if ((hc_retired & bit) == 0) {
		hc_free |= bit;
	}
	hc_in_flight--;
	if (hc_free == 0 && hc_in_flight == 0) {
		hc_dead = true;                 /* (every slot retired: nothing left to read with) */
	}
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Bytes [offset, offset + len) of logical unit lun into dst: the blocks that cover them, a slot's
 * buffer at a time, with as many slots in flight at once as are free (at least one), the wanted
 * bytes copied out of each as it is done.
 */
/* bytes [at, at + n) of a scattered destination (ufshc_readv) filled from src */
static void
hc_scatter(const struct ufshc_seg *seg, uint32_t nseg, uint64_t at, const uint8_t *src, uint64_t n)
{
	for (uint32_t i = 0; i < nseg && n > 0; i++) {
		if (at >= seg[i].len) {
			at -= seg[i].len;
			continue;
		}
		uint64_t c = seg[i].len - at < n ? seg[i].len - at : n;

		memcpy(seg[i].va + at, src, (size_t)c);
		src += c;
		n -= c;
		at = 0;
	}
}

int
ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
	struct ufshc_seg one = { dst, len };

	return ufshc_readv(lun, offset, &one, 1, len);
}

int
ufshc_readv(uint8_t lun, uint64_t offset, const struct ufshc_seg *seg, uint32_t nseg, uint64_t len)
{
	struct {
		struct hc_slot *slot;
		uint32_t lba, blocks, skip, take;
		uint64_t at;                            /* where its bytes go: a position in the destination */
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	uint64_t at = 0;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	while ((len > 0 && error == 0) || head != tail) {
		/* as many more reads as there are free slots (and one, waiting for it, if none is in flight) */
		while (len > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t first = offset / BLOCK, skip = offset % BLOCK;
			uint64_t blocks = (skip + len + BLOCK - 1) / BLOCK, take;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;                  /* the path went off while waiting */
				}
				break;
			}
			if (blocks > per) {
				blocks = per;
			}
			if (first + blocks > 0xffffffffULL) {
				hc_give(s);
				error = EINVAL;
				break;
			}
			take = blocks * BLOCK - skip;
			if (take > len) {
				take = len;
			}
			hc_make_read(&c, lun, (uint8_t)s->number, (uint32_t)first, (uint32_t)blocks);
			/* nothing of the buffer is left in a cache to be written back over what the controller writes */
			FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);
			e = hc_place(s, &c, (uint32_t)blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s, false);
			}
			if (e == 0 && hc_hang_after != 0 && hc_requests >= hc_hang_after &&
			    os_atomic_cmpxchg(&hc_hanging, 0, 1, relaxed)) {
				hc_hang(s->number);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = (uint32_t)first;
			q[tail % SLOTS].blocks = (uint32_t)blocks;
			q[tail % SLOTS].skip = (uint32_t)skip;
			q[tail % SLOTS].take = (uint32_t)take;
			q[tail % SLOTS].at = at;
			tail++;
			offset += take;
			at += take;
			len -= take;
		}
		/* the oldest one done, copied out, its slot free again */
		if (head != tail) {
			typeof(q[0]) *e = &q[head % SLOTS];
			char what[48];
			int r;

			snprintf(what, sizeof(what), "LUN %u, blocks %u..%u", lun, e->lba, e->lba + e->blocks - 1);
			r = hc_complete(e->slot, what, false);
			if (r == 0) {
				FlushPoC_DcacheRegion((vm_offset_t)e->slot->data, (size_t)e->blocks * BLOCK);
				os_atomic_inc(&hc_requests, relaxed);
				os_atomic_add(&hc_bytes, (uint64_t)e->blocks * BLOCK, relaxed);
				if (error == 0) {
					hc_scatter(seg, nseg, e->at, e->slot->data + e->skip, e->take);
				}
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(e->slot);                       /* (a slot that never came back is not used again) */
			}
			head++;
		}
	}
	return error;
}

/* ---- writes (ufs_native_write=): the gate, the windows, SYNCHRONIZE CACHE ---- */

int
ufshc_write_gate(void)
{
	return hc_gate_now();
}

/* [lba, lba + nblocks) entirely inside the window the gate allows now (false with the gate off) */
bool
ufshc_write_allowed(uint64_t lba, uint32_t nblocks)
{
	return hc_gate_now() != GATE_OFF && hc_window_ok(hc_gate_now(), lba, nblocks);
}

/* an answer that is worth one more try: BUSY, or a unit attention (a reset or power-on the device announces once) */
static bool
hc_retryable(const struct hc_slot *s)
{
	return s->status == 0x08 || (s->status == 0x02 && s->sense_key == 0x06);
}

/*
 * One SYNCHRONIZE CACHE(10) of the whole of LUN 0: what was written and has finished before this is
 * rung is on the flash when it comes back. after_take_back: the loader is taking the controller
 * back and waits for this (hc_watch).
 */
static int
hc_sync_cmd(bool after_take_back)
{
	struct hc_slot *s;
	struct hc_cmd c;
	int e = 0;

	if (hc_gate_now() == GATE_OFF) {
		return EPERM;
	}
	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	s = hc_take(true);
	if (s == NULL) {
		return ENXIO;
	}
	for (int attempt = 0; attempt < 2; attempt++) {
		hc_make_sync(&c, 0, (uint8_t)s->number);
		e = hc_place(s, &c, 0);
		if (e == 0) {
			e = hc_ring(s, after_take_back);
		}
		if (e == 0) {
			e = hc_complete(s, "SYNCHRONIZE CACHE", false);
		}
		if (e == 0 || e == ETIMEDOUT || !hc_retryable(s) || attempt == 1) {
			break;
		}
	}
	if (e != ETIMEDOUT) {
		hc_give(s);
	}
	if (e == 0) {
		os_atomic_inc(&hc_wr_syncs, relaxed);
	}
	return e;
}

/* what was written is on the flash (nothing to do, and no command, if nothing was written since the last time) */
int
ufshc_sync(void)
{
	int e;

	if (!os_atomic_cmpxchg(&hc_dirty, 1, 0, relaxed)) {
		return 0;
	}
	e = hc_sync_cmd(false);
	if (e != 0) {
		hc_dirty = 1;                           /* (not known to be on the flash) */
	}
	return e;
}

/*
 * nblocks blocks of 4096 bytes from buf (this kernel's memory, any alignment: each piece is copied
 * into a slot's own buffer) to LUN 0 at absolute block lba -- only inside the window the gate allows,
 * which ufshc_write_allowed says and the whitelist says again, before the doorbell. As many slots
 * in flight as are free. fua: each write goes to the flash before it is answered (else ufshc_sync
 * makes sure). Returns 0, or the first error; blocks before it may have been written.
 */
int
ufshc_write(uint64_t lba, uint32_t nblocks, const void *buf, bool fua)
{
	struct {
		struct hc_slot *slot;
		uint64_t lba;
		uint32_t blocks;
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	const uint8_t *src = buf;
	uint64_t next = lba;
	uint32_t left = nblocks;
	int error = 0;

	if (nblocks == 0 || buf == NULL) {
		return EINVAL;
	}
	if (!ufshc_write_allowed(lba, nblocks)) {
		if (os_atomic_inc(&hc_wr_refused, relaxed) < 8) {
			hc_say("ufs: native: a write of %u blocks at %llu is not inside the window (gate %d): refused\n", nblocks, lba,
			    hc_gate_now());
		}
		return EPERM;
	}
	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	while ((left > 0 && error == 0) || head != tail) {
		while (left > 0 && error == 0 && tail - head < SLOTS) {
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			uint32_t chunk = left < per ? left : per;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;
				}
				break;
			}
			memcpy(s->data, src, (size_t)chunk * BLOCK);
			/* out to memory for the controller to read; nothing is invalidated after (the controller does not change it) */
			hakios_cache_clean((uintptr_t)s->data, (uintptr_t)s->data + (size_t)chunk * BLOCK);
			hc_make_write(&c, 0, (uint8_t)s->number, (uint32_t)next, chunk, fua);
			e = hc_place(s, &c, chunk * BLOCK);
			if (e == 0) {
				hc_dirty = 1;
				e = hc_ring(s, false);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = next;
			q[tail % SLOTS].blocks = chunk;
			tail++;
			next += chunk;
			src += (size_t)chunk * BLOCK;
			left -= chunk;
		}
		if (head != tail) {
			typeof(q[0]) *w = &q[head % SLOTS];
			char what[56];
			int r;

			snprintf(what, sizeof(what), "WRITE LUN 0, blocks %llu..%llu", w->lba, w->lba + w->blocks - 1);
			r = hc_complete(w->slot, what, false);
			if (r != 0 && r != ETIMEDOUT && hc_retryable(w->slot)) {
				/* once more, the same command from the same buffer (it is still in the slot) */
				struct hc_cmd c;

				hc_make_write(&c, 0, (uint8_t)w->slot->number, (uint32_t)w->lba, w->blocks, fua);
				r = hc_place(w->slot, &c, w->blocks * BLOCK);
				if (r == 0) {
					r = hc_ring(w->slot, false);
				}
				if (r == 0) {
					r = hc_complete(w->slot, what, false);
				}
			}
			if (r == 0) {
				hc_dirty = 1;
				os_atomic_inc(&hc_wr_requests, relaxed);
				os_atomic_add(&hc_wr_blocks, w->blocks, relaxed);
			} else {
				os_atomic_inc(&hc_wr_errors, relaxed);
				if (error == 0) {
					error = r;
				}
			}
			if (r != ETIMEDOUT) {
				hc_give(w->slot);
			}
			head++;
		}
	}
	return error;
}

/* ---- the GPT check: the write gate opens only if the disk is what the windows were made for ---- */

#define GPT_TABLE_MAX       256                 /* entries (a phone's has 128 of 128 bytes) */

struct hc_gpt_scratch {
	uint8_t block[BLOCK];
	uint64_t first[GPT_TABLE_MAX], last[GPT_TABLE_MAX];
};

static uint32_t
hc_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
hc_le64(const uint8_t *p)
{
	return (uint64_t)hc_le32(p) | (uint64_t)hc_le32(p + 4) << 32;
}

/*
 * One GPT header (at header_lba) and its table, read through this driver: signature, revision, header
 * size, its CRC32, its own and its twin's place, the table's CRC32; then 'darwin' must be there
 * exactly once, with the first and last block of the constants, inside the usable area and
 * overlapping no other entry. NULL if all is right (and *alt is the header's twin, *index the
 * darwin entry's), else what is not.
 */
static const char *
hc_gpt_one(struct hc_gpt_scratch *g, uint64_t header_lba, bool backup, uint64_t *alt, uint32_t *index)
{
	uint8_t *h = g->block;
	uint64_t entries_lba, first_usable, last_usable;
	uint32_t hsize, want, count, esize, ecrc, got, crc = 0, remaining, n = 0, darwin_n = 0, darwin_at = 0;

	if (ufshc_read(0, header_lba * BLOCK, h, BLOCK) != 0) {
		return "the header could not be read";
	}
	if (memcmp(h, "EFI PART", 8) != 0 || hc_le32(h + 8) != 0x00010000) {
		return "no GPT header (signature or revision)";
	}
	hsize = hc_le32(h + 12);
	if (hsize < 92 || hsize > BLOCK) {
		return "an odd header size";
	}
	want = hc_le32(h + 16);
	memset(h + 16, 0, 4);
	got = crc32(0, h, hsize);
	if (got != want) {
		return "the header's CRC32 is wrong";
	}
	if (hc_le64(h + 24) != header_lba) {
		return "the header is not where it says it is";
	}
	*alt = hc_le64(h + 32);
	if (backup ? *alt != 1 : *alt <= 1) {
		return "the twin header is not where it should be";
	}
	first_usable = hc_le64(h + 40);
	last_usable = hc_le64(h + 48);
	entries_lba = hc_le64(h + 72);
	count = hc_le32(h + 80);
	esize = hc_le32(h + 84);
	ecrc = hc_le32(h + 88);
	if (esize != 128 || count == 0 || count > GPT_TABLE_MAX) {
		return "a table of entries other than 128 bytes, 1 to 256 of them";
	}
	if (entries_lba == header_lba || entries_lba < 2 || entries_lba > 0xffffffffULL) {
		return "a table in an odd place";
	}
	for (remaining = count * esize; remaining > 0;) {
		uint32_t take = remaining < BLOCK ? remaining : BLOCK;

		if (ufshc_read(0, (entries_lba + (uint64_t)((count * esize - remaining) / BLOCK)) * BLOCK, g->block, BLOCK) != 0) {
			return "the table could not be read";
		}
		crc = crc32(crc, g->block, take);
		for (uint32_t i = 0; i < take / esize; i++) {
			const uint8_t *e = g->block + i * esize;
			bool empty = true, named = true;
			static const char name[] = "darwin";

			for (int k = 0; k < 16; k++) {
				if (e[k] != 0) {
					empty = false;
				}
			}
			if (empty) {
				continue;
			}
			g->first[n] = hc_le64(e + 32);
			g->last[n] = hc_le64(e + 40);
			if (g->first[n] > g->last[n]) {
				return "an entry that ends before it starts";
			}
			for (unsigned k = 0; k < sizeof(name); k++) {      /* UTF-16LE, up to the 0 after 'darwin' */
				if (e[56 + 2 * k] != (uint8_t)name[k] || e[56 + 2 * k + 1] != 0) {
					named = false;
				}
			}
			if (named) {
				darwin_n++;
				darwin_at = n;
				*index = (uint32_t)((count * esize - remaining) / esize + i + 1);       /* 1-based, as sda33 */
			}
			n++;
		}
		remaining -= take;
	}
	if (crc != ecrc) {
		return "the table's CRC32 is wrong";
	}
	if (darwin_n != 1) {
		return "there is not exactly one entry named darwin";
	}
	if (g->first[darwin_at] != DARWIN_FIRST_LBA || g->last[darwin_at] != DARWIN_LAST_LBA) {
		return "the darwin entry is not the blocks the windows were made for";
	}
	if (first_usable > DARWIN_FIRST_LBA || last_usable < DARWIN_LAST_LBA) {
		return "darwin is outside the usable area";
	}
	for (uint32_t i = 0; i < n; i++) {
		if (i != darwin_at && g->first[i] <= DARWIN_LAST_LBA && g->last[i] >= DARWIN_FIRST_LBA) {
			return "another entry overlaps darwin";
		}
	}
	return NULL;
}

/*
 * Once, with the list in and proven (the end of the first ufshc_switch_in), if the boot-arg asked
 * for a gate: the primary GPT, then the backup it points to; both must pass. Then, and only then,
 * the gate is what was asked. A failure keeps it 0 for good, and says why.
 */
static void
hc_gpt_verify(void)
{
	struct hc_gpt_scratch *g;
	uint64_t alt = 0, alt2 = 0;
	uint32_t index = 0, index2 = 0;
	const char *why;

	hc_gate_checked = true;
	if ((hc_gate_asked == GATE_OFF && hc_gpt_only == 0) || (hc_gate_dead && hc_gpt_only == 0)) {
		return;
	}
	g = kalloc_data(sizeof(*g), Z_WAITOK | Z_ZERO);
	if (g == NULL) {
		hc_gate_dead = true;
		hc_say("ufs: native: write gate stays 0: no memory for the GPT check\n");
		return;
	}
	why = hc_gpt_one(g, 1, false, &alt, &index);
	if (why != NULL) {
		hc_say("ufs: native: write gate stays 0: the primary GPT: %s\n", why);
	} else if ((why = hc_gpt_one(g, alt, true, &alt2, &index2)) != NULL) {
		hc_say("ufs: native: write gate stays 0: the backup GPT (header at block %llu): %s\n", alt, why);
	} else if (index != index2) {
		why = "the two tables put darwin in different places";
		hc_say("ufs: native: write gate stays 0: %s (%u, %u)\n", why, index, index2);
	}
	kfree_data(g, sizeof(*g));
	if (why != NULL) {
		hc_gate_dead = true;
		hc_gate = GATE_OFF;
		return;
	}
	hc_say("ufs: native: GPT checked (primary at block 1, backup at %llu, CRC32s right): 'darwin' is entry %u, blocks %llu..%llu, "
	    "alone there\n", alt, index, DARWIN_FIRST_LBA, DARWIN_LAST_LBA);
	if (hc_gate_asked == GATE_OFF || hc_gate_dead) {
		/* (ufs_native_gpt=1 alone: the check was all that was asked; the gate stays 0) */
		hc_say("ufs: native: write gate 0 (ufs_native_write=0 or ufs_native_gpt only%s): the GPT was only looked at\n",
		    hc_gate_dead ? ", or a self-test failed" : "");
		return;
	}
	hc_say("ufs: native: WRITE GATE %d (%s)\n", hc_gate_asked,
	    hc_gate_asked == GATE_SCRATCH ? "scratch: blocks 15288315.., the last 64 MiB" : "data volume: blocks 12158976..15288314");
	if (index != 33) {
		hc_say("ufs: native: (note: the entry's number is %u, not the 33 the board file says; its name and blocks are what count)\n",
		    index);
	}
	hc_gate = hc_gate_asked;
}

/*
 * ufs_native_hipa=1: a buffer above 4 GiB of physical memory (a page of the kernel's, picked out of
 * a few MB) read into by the controller must hold what a read into a low buffer holds. The PRD has
 * a 64-bit address and the controller says it has 64-bit addressing, but nobody has shown it on
 * this phone. Four blocks from the GPT header's place; reads only.
 */
static void
hc_hipa_test(void)
{
	vm_offset_t va = 0;
	vm_size_t size = 1024 * PAGE_SIZE;
	uint32_t blocks = PAGE_SIZE / BLOCK < 4 ? (uint32_t)(PAGE_SIZE / BLOCK) : 4;
	uint8_t *low;
	vm_offset_t high = 0;
	uint64_t high_pa = 0;

	hc_hipa_done = true;
	if (kmem_alloc(kernel_map, &va, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		hc_say("ufs: native: hipa: no memory to look for a page above 4 GiB\n");
		return;
	}
	for (vm_offset_t p = va; p < va + size; p += PAGE_SIZE) {
		uint64_t pa = kvtophys(p);

		if (pa >= (1ULL << 32)) {
			high = p;
			high_pa = pa;
			break;
		}
	}
	low = kalloc_data(blocks * BLOCK, Z_WAITOK | Z_ZERO);
	if (high == 0 || low == NULL) {
		hc_say("ufs: native: hipa: %s\n", high == 0 ? "no page above 4 GiB among 1024 pages tried: nothing to test" : "no memory");
	} else {
		struct hc_slot *s = hc_take(true);
		struct hc_slot saved;
		struct hc_cmd c;
		int e;

		if (s == NULL) {
			hc_say("ufs: native: hipa: no slot\n");
		} else {
			saved = *s;
			s->data = (uint8_t *)high;
			s->data_pa = high_pa;
			bzero((void *)high, blocks * BLOCK);
			FlushPoC_DcacheRegion(high, (size_t)blocks * BLOCK);
			hc_make_read(&c, 0, (uint8_t)s->number, 1, blocks);
			e = hc_place(s, &c, blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s, false);
			}
			if (e == 0) {
				e = hc_complete(s, "hipa read above 4 GiB", false);
			}
			if (e == 0) {
				FlushPoC_DcacheRegion(high, (size_t)blocks * BLOCK);
			}
			s->data = saved.data;
			s->data_pa = saved.data_pa;
			if (e != ETIMEDOUT) {
				hc_give(s);
			}
			if (e != 0) {
				hc_say("ufs: native: hipa: the read into the page at PA %llx FAILED (%d)\n", high_pa, e);
			} else if (ufshc_read(0, BLOCK, low, blocks * BLOCK) != 0) {
				hc_say("ufs: native: hipa: the comparison read into a low buffer failed\n");
			} else {
				bool same = memcmp(low, (void *)high, blocks * BLOCK) == 0;

				hc_say("ufs: native: hipa: a read of %u blocks into the page at PA %llx (above 4 GiB) %s a read into a low buffer\n",
				    blocks, high_pa, same ? "is the SAME as" : "DIFFERS FROM (above-4-GiB buffers do not work: keep buffers low)");
			}
		}
	}
	if (low != NULL) {
		kfree_data(low, blocks * BLOCK);
	}
	kmem_free(kernel_map, va, size);
}

/* ---- handing the controller back: quiet ---- */

/*
 * The loader handed the list back to this kernel (take_back is 0 again) after a quiet hand-over that had taken the interrupt
 * off: arm it afresh, with UEFI's IE and UTRIACR as they are now, if this list is the one in the controller and idle.
 */
static void
hc_irq_rearm_after_handover(void)
{
	boolean_t istate;

	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	if (!hc_in) {
		hc_irq_disarmed_by_watch = false;       /* (the next switch-in arms it) */
	} else if (!hc_closed && !hc_dead && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1) != 0 && hc_read(UFSHC_UTRLDBR) == 0) {
		hc_is_in = hc_read(UFSHC_IS);
		hc_irq_arm();
		hc_irq_disarmed_by_watch = false;
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Every hc_take_back_idle_ms (ufs_take_back_ms, default 1000: a safety bound, see there), or every hc_watch_ms (ufs_native_watch_ms, default 10; 0: never)
 * while a handover is pending (see hc_watcher), the loader's take_back is looked at.
 * Seen: nothing more is rung (hc_ring), what is in flight is waited for (1 s at most), the cache
 * synchronized if anything was written since the last time, and then quiet = 1 in the shared page
 * (the loader waits 3 s for it), the line cleaned out of this kernel's cache. Not said if what is in
 * flight does not finish or the synchronize fails: the loader's old path (UTRLCLR) takes over.
 */
static void
hc_watch_once(void)
{
	volatile uint32_t *quiet = hc_loader.quiet;
	uint64_t t;
	int e = 0;

	if (quiet == NULL) {
		return;
	}
	if (*hc_loader.take_back == 0) {
		hc_quiet_said = false;
		if (hc_irq_disarmed_by_watch) {
			hc_irq_rearm_after_handover();
		}
		return;
	}
	if (hc_quiet_said || hc_closed) {
		return;
	}
	hc_quiet_said = true;
	/*
	 * The interrupt is taken off first of all, before what is in flight is waited for: UEFI's IE and UTRIACR are back
	 * and the SPI is masked on every way out of here, "not quiet" included (the loader's old path then takes the
	 * controller with UTRLCLR, and a loader built before 2026-12-12 does not put IE back itself). What is in flight
	 * still finishes: its waiter sees the doorbell bit at the end of its next 5 ms sleep, and the synchronize below is
	 * polled. If the loader hands the list back instead, hc_irq_rearm_after_handover() arms it again once idle.
	 */
	if (hc_irq_armed) {
		hc_irq_disarmed_by_watch = true;
		hc_irq_disarm();
	}
	if (hc_in) {
		for (t = mach_absolute_time(); hc_in_flight != 0 && hc_us_since(t) < 1000000;) {
			IOSleep(1);
		}
		if (hc_in_flight != 0) {
			hc_say("ufs: native: take_back seen: %u still in flight after 1 s: not quiet\n", hc_in_flight);
			return;
		}
		if (hc_dirty != 0 && hc_gate_now() != GATE_OFF && !hc_dead) {
			if (os_atomic_cmpxchg(&hc_dirty, 1, 0, relaxed)) {
				e = hc_sync_cmd(true);
				if (e != 0) {
					hc_dirty = 1;
				}
			}
		}
		if (e != 0) {
			hc_say("ufs: native: take_back seen: the synchronize failed (%d): not quiet\n", e);
			return;
		}
	}
	/* (the loader takes the controller on as soon as it sees this: the interrupt was taken off above, before it does) */
	*quiet = 1;
	hakios_barrier();
	hakios_cache_clean((uintptr_t)quiet, (uintptr_t)quiet + sizeof(*quiet));
	hc_say("ufs: native: take_back seen: nothing in flight, cache %s: quiet\n", hc_wr_syncs != 0 ? "synchronized" : "(nothing was written)");
}

/*
 * boot-arg ufs_native_watch_dark_ms=N (default 1000; 100 = the old look; 0: no change): the look while the screen is dark
 * (backlight.c). Same reasoning as ufs_take_back_ms: the loader's take_back is never set by a kernel-side event, and the
 * loader waits 3 s for the answer, so the dark look is a 1 s safety bound too (100 ms was 10 wakes/s while dark).
 */
extern volatile uint32_t hakios_screen_dark;
static uint32_t hc_watch_dark_ms = 1000;

/*
 * boot-arg dark_pm (bit 0x8 = peripherals; default 0, all off; one mask shared by every driver's dark-screen power savings):
 * with the bit set, while the screen is dark (hakios_screen_dark) the UFS auto-hibernate timer (AHIT, 10 ms) is on if the
 * firmware left it off, so that the link rests in Hibern8 between the rare commands; the value read before is written back
 * when the screen is lit, and again before the loader gets the controller back (hakios_ufs_quiesce). Log lines "dark_pm periph: ufs".
 */
#define DARK_PM_PERIPH          0x8u
#define HC_AHIT_DARK            ((3u << 10) | 10u)      /* 10 x 1 ms */
static uint32_t hc_dark_pm;
static uint32_t hc_ahit_saved;
static volatile bool hc_ahit_changed;

static void
hc_dark_pm_edge(bool dark)
{
	static bool last_dark;

	if (dark == last_dark) {
		return;                 /* (edges only: the watcher calls this every look, and a "left as it is" said once per dark) */
	}
	last_dark = dark;
	if (dark && !hc_ahit_changed) {
		uint32_t before;
		static bool unsupported_said;

		/*
		 * (review 2026-12-13) AHIT exists from UFSHCI 3.0 on, with CAP bit 23 (AUTOH8); this phone's controller says VER 2.1
		 * (logs/154559): there the register is reserved and nothing is written. Never while the loader has asked for the
		 * controller back (take_back) or after the end (hc_closed): the loader is to find the firmware's AHIT.
		 */
		if (hc_closed || (hc_loader.take_back != NULL && *hc_loader.take_back != 0)) {
			return;
		}
		if ((hc_read(UFSHC_CAP) & (1u << 23)) == 0 || ((hc_read(UFSHC_VER) >> 8) & 0xf) < 3) {
			if (!unsupported_said) {
				unsupported_said = true;
				hc_say("dark_pm periph: ufs: dark: no auto-hibernate on this controller (VER %08x, CAP %08x): AHIT not written\n",
				    hc_read(UFSHC_VER), hc_read(UFSHC_CAP));
			}
			return;
		}
		before = hc_read(UFSHC_AHIT);
		if ((before & 0x3ff) != 0 || hc_dead || !hc_in) {
			hc_say("dark_pm periph: ufs: dark: AHIT %08x left as it is (%s)\n", before,
			    (before & 0x3ff) != 0 ? "auto-hibernate already on" : "list not in or controller dead");
			return;
		}
		hc_ahit_saved = before;
		hc_ahit_changed = true;
		hc_write(UFSHC_AHIT, HC_AHIT_DARK);
		hc_say("dark_pm periph: ufs: dark: AHIT %08x -> %08x (read back %08x)\n", before, HC_AHIT_DARK, hc_read(UFSHC_AHIT));
	} else if (!dark && hc_ahit_changed) {
		hc_write(UFSHC_AHIT, hc_ahit_saved);
		hc_ahit_changed = false;
		hc_say("dark_pm periph: ufs: wake: AHIT back to %08x (read back %08x, HCS %08x)\n", hc_ahit_saved,
		    hc_read(UFSHC_AHIT), hc_read(UFSHC_HCS));
	}
}

static void
hc_watcher(__unused void *arg, __unused wait_result_t wr)
{
	PE_parse_boot_argn("ufs_native_watch_dark_ms", &hc_watch_dark_ms, sizeof(hc_watch_dark_ms));
	PE_parse_boot_argn("ufs_take_back_ms", &hc_take_back_idle_ms, sizeof(hc_take_back_idle_ms));
	PE_parse_boot_argn("dark_pm", &hc_dark_pm, sizeof(hc_dark_pm));
	if (hc_watch_dark_ms > 1000) {
		hc_watch_dark_ms = 1000;
	}
	if (hc_take_back_idle_ms > 1000) {
		hc_take_back_idle_ms = 1000;
	}
	if (hc_take_back_idle_ms == 0) {
		hc_take_back_idle_ms = 1;       /* (IOSleep(0) would spin) */
	}
	for (;;) {
		/* the 10 ms look only while a handover is pending: take_back set, or the interrupt not yet armed again after one */
		uint32_t period = (hc_loader.take_back != NULL && *hc_loader.take_back != 0) || hc_irq_disarmed_by_watch ?
		    hc_watch_ms : hc_take_back_idle_ms;

		if (hakios_screen_dark != 0 && hc_watch_dark_ms > period) {
			period = hc_watch_dark_ms;
		}
		IOSleep(period);
		if ((hc_dark_pm & DARK_PM_PERIPH) != 0) {
			/* (the loader asking for the controller back counts as lit: it gets the firmware's AHIT first) */
			hc_dark_pm_edge(hakios_screen_dark != 0 && !(hc_loader.take_back != NULL && *hc_loader.take_back != 0));
		}
		hc_watch_once();
	}
}

/*
 * At the very end (hakios_ufs_quiesce: the other processors stopped, no locks): written data not yet
 * synchronized is synchronized by a command put into slot 0 and rung directly, the doorbell polled
 * (2 s), slot 0 made a TEST UNIT READY again. The same whitelist and the same last look as any ring.
 */
static void
hc_quiesce_sync(void)
{
	struct hc_slot *s = &hc_slots[SLOT_PROOF];
	struct hc_cmd c;
	uint64_t t;
	uint32_t ocs;
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;

	for (t = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(t) < 1000000;) {
		__builtin_arm_yield();
	}
	/* (the same conditions as hc_ring: this list in and running, the loader not taking the controller back) */
	if (hc_read(UFSHC_UTRLDBR) != 0 || hc_gate_now() == GATE_OFF || hc_read(UFSHC_UTRLBA) != hc_list_lo ||
	    hc_read(UFSHC_UTRLBAU) != hc_list_hi || (hc_read(UFSHC_UTRLRSR) & 1) == 0 || *hc_loader.take_back != 0 ||
	    (hc_retired & 1)) {
		hc_say_late("ufs: native: at the end: written data NOT synchronized (doorbell %08x, gate %d)\n",
		    hc_read(UFSHC_UTRLDBR), hc_gate_now());
		return;
	}
	hc_make_sync(&c, 0, SLOT_PROOF);
	if (hc_place(s, &c, 0) != 0 || !hc_slot_still_permitted(s, false)) {
		hc_say_late("ufs: native: at the end: the synchronize was not put in slot 0\n");
		return;
	}
	hc_write(UFSHC_UTRLDBR, 1);
	for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLDBR) & 1) && hc_us_since(t) < 2000000;) {
		__builtin_arm_yield();
	}
	hakios_barrier();
	ocs = s->utrd[2] & 0xff;
	if ((hc_read(UFSHC_UTRLDBR) & 1) || ocs != OCS_SUCCESS || r[7] != 0) {
		hc_say_late("ufs: native: at the end: SYNCHRONIZE CACHE did not go well (doorbell %08x, OCS %x, status %02x)\n",
		    hc_read(UFSHC_UTRLDBR), ocs, r[7]);
		if (hc_read(UFSHC_UTRLDBR) & 1) {
			hc_retired |= 1;
		}
	} else {
		hc_dirty = 0;
		hc_say_late("ufs: native: at the end: written data synchronized\n");
	}
	hc_make_tur(&c, (uint8_t)__builtin_ctz(hc_lun_mask), SLOT_PROOF);
	(void)hc_place(s, &c, 0);
}

/* ---- the proof, and the switches ---- */

/* UEFI's slot 0 holds a read (what the controller would run were it to take no notice of this list) */
static const char *
hc_uefi_slot0(uint8_t *upiu, uint32_t *dw0)
{
	uint64_t ucd = (uint64_t)hc_uefi_list[5] << 32 | hc_uefi_list[4];
	volatile const uint8_t *u;

	*dw0 = hc_uefi_list[0];
	if (ucd < hc_uefi_map_pa || ucd + 32 > hc_uefi_map_pa + hc_uefi_map_size) {
		return "UEFI's command descriptor is not where it was";
	}
	u = (volatile const uint8_t *)(hc_uefi_map_va + (ucd - hc_uefi_map_pa));
	for (int i = 0; i < 32; i++) {
		upiu[i] = u[i];
	}
	return hc_refusal(upiu, *dw0, 0xff, true) == NULL ? NULL : "UEFI's slot 0 does not hold a read";
}

/* This kernel's slot 0: TEST UNIT READY rung, and its status must come back in this list */
static int
hc_prove(void)
{
	struct hc_slot *s = &hc_slots[SLOT_PROOF];
	struct hc_cmd c;
	uint32_t ocs;
	int e;

	hc_make_tur(&c, (uint8_t)__builtin_ctz(hc_lun_mask), SLOT_PROOF);
	e = hc_place(s, &c, 0);
	if (e == 0) {
		e = hc_ring(s, false);
	}
	if (e == 0) {
		e = hc_complete(s, "the proof's TEST UNIT READY", true);
	}
	ocs = s->utrd[2] & 0xff;
	hc_proofs++;
	if (e != 0 || ocs != OCS_SUCCESS) {
		hc_say("ufs: native: proof FAILED (%d): this list's slot 0 has OCS %x after its doorbell -- the controller "
		    "did not run it from this list\n", e, ocs);
		return e != 0 ? e : EIO;
	}
	lck_mtx_lock(&hc_lock);
	hc_proven = true;
	lck_mtx_unlock(&hc_lock);
	hc_say("ufs: native: proof: TEST UNIT READY in this list's slot 0 came back here (OCS 0, response %02x, status %02x)\n",
	    ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 6], ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 7]);
	return 0;
}

struct hc_put_back_result {
	uint32_t db_before, db_after_clear, lo, hi, rsr, db, is, cnr, cnr_ours;
	bool cleared, ok;
};

/*
 * UEFI's list back into the controller: what is in flight waited for (1 s), cleared if it does
 * not finish (every slot of this list is this kernel's), the list stopped, UEFI's address
 * written, the list started, read back. Interrupts off, no locks, no printing (the quiesce).
 */
static void
hc_put_back(struct hc_put_back_result *r)
{
	uint64_t t;

	bzero(r, sizeof(*r));
	hc_irq_disarm();                        /* (SPI masked, UEFI's IE and UTRIACR back, UTRCS cleared -- before anything else) */
	for (t = mach_absolute_time(); (r->db_before = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
		__builtin_arm_yield();
	}
	if (r->db_before != 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi) {
		r->cleared = true;
		hc_retired |= r->db_before;     /* (the device is not told: it may yet finish them) */
		hc_free &= ~r->db_before;
		hc_write(UFSHC_UTRLCLR, 0);
		for (t = mach_absolute_time(); (r->db_after_clear = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
	}
	/* the completion notifications this kernel's requests left: exactly those bits, written with ones */
	r->cnr_ours = hc_read(UFSHC_UTRLCNR) & ~hc_cnr_in;
	if (r->cnr_ours != 0) {
		hc_write(UFSHC_UTRLCNR, r->cnr_ours);
	}
	hc_write(UFSHC_UTRLRSR, 0);
	for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
		__builtin_arm_yield();
	}
	hc_write(UFSHC_UTRLBA, hc_loader.uefi_lo);
	hc_write(UFSHC_UTRLBAU, hc_loader.uefi_hi);
	hc_write(UFSHC_UTRLRSR, 1);
	r->lo = hc_read(UFSHC_UTRLBA);
	r->hi = hc_read(UFSHC_UTRLBAU);
	r->rsr = hc_read(UFSHC_UTRLRSR);
	r->db = hc_read(UFSHC_UTRLDBR);
	r->is = hc_read(UFSHC_IS);
	r->cnr = hc_read(UFSHC_UTRLCNR);
	r->ok = r->lo == hc_loader.uefi_lo && r->hi == hc_loader.uefi_hi && (r->rsr & 1);
	if (r->ok) {
		*hc_loader.list_in = 0;
		(*hc_loader.switched_out)++;
		hc_switch_out_count++;
	}
}

static void
hc_put_back_print(const char *why, const struct hc_put_back_result *r, bool late)
{
	void (*say)(const char *, ...) = late ? hc_say_late : hc_say;

	if (r->cleared) {
		say("ufs: native: %s: doorbell %08x did not clear in 1 s: this kernel's slots cleared (UTRLCLR), doorbell "
		    "then %08x\n", why, r->db_before, r->db_after_clear);
	}
	say("ufs: native: %s: transfer list %s UEFI's %08x:%08x (run %u, doorbell %08x; IS %08x, at the switch %08x; "
	    "completion %08x after clearing this kernel's %08x, at the switch %08x%s)\n", why, r->ok ? "back to" :
	    "NOT BACK TO", r->hi, r->lo, r->rsr, r->db, r->is, hc_is_in, r->cnr, r->cnr_ours, hc_cnr_in,
	    r->cnr == hc_cnr_in ? ", as it was" : ", NOT AS IT WAS");
}

/*
 * This kernel's list into the controller (the caller holds the loader's mailbox: nothing is asked
 * of UEFI meanwhile). prove: then slot 0's TEST UNIT READY, before anything is read.
 */
int
ufshc_switch_in(bool prove)
{
	uint32_t lo, hi, db, rsr, hcs, uefi_dw0 = 0;
	uint8_t uefi_upiu[32] = { 0 };
	const char *no = NULL;
	struct hc_put_back_result undo;
	boolean_t istate;
	bool undone = false;

	if (!hc_usable || hc_dead || hc_closed) {
		return ENXIO;
	}
	lck_mtx_lock(&hc_lock);
	if (hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	istate = ml_set_interrupts_enabled(FALSE);
	if (*hc_loader.take_back != 0) {
		no = "the loader has taken the controller back";
	} else if (hc_retired & (1u << SLOT_PROOF)) {
		no = "the proof's slot was cleared once, and its command may yet come back";
	} else {
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
	}
	lo = hc_read(UFSHC_UTRLBA);
	hi = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	hcs = hc_read(UFSHC_HCS);
	if (no == NULL) {
		if (lo != hc_loader.uefi_lo || hi != hc_loader.uefi_hi) {
			no = "the controller's list is not UEFI's";
		} else if (db != 0) {
			no = "a request in flight";
		} else if ((rsr & 1) == 0 || (hcs & HCS_UTRLRDY) == 0) {
			no = "the list is not running, or not ready";
		}
	}
	if (no == NULL) {
		uint64_t t;

		hc_is_in = hc_read(UFSHC_IS);
		hc_cnr_in = hc_read(UFSHC_UTRLCNR);
		hc_write(UFSHC_UTRLRSR, 0);
		for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLRSR) & 1) {
			no = "the list did not stop";
			hc_write(UFSHC_UTRLRSR, 1);     /* (UEFI's list, running, as it was) */
		} else {
			hc_write(UFSHC_UTRLBA, hc_list_lo);
			hc_write(UFSHC_UTRLBAU, hc_list_hi);
			hc_write(UFSHC_UTRLRSR, 1);
			lo = hc_read(UFSHC_UTRLBA);
			hi = hc_read(UFSHC_UTRLBAU);
			rsr = hc_read(UFSHC_UTRLRSR);
			if (lo != hc_list_lo || hi != hc_list_hi || (rsr & 1) == 0) {
				no = "the controller did not take this list";
				hc_put_back(&undo);
				undone = true;
				hc_lost = !undo.ok;
			} else {
				hc_in = true;
				hc_irq_arm();           /* (ufs_native_irq=1 only: IE = UTRCE, the SPI on) */
				hc_proven = !prove;     /* (no read is rung before the proof has come back) */
				*hc_loader.cnr_at_switch = hc_cnr_in;
				*hc_loader.list_in = 1;
				(*hc_loader.switched_in)++;
				hc_switch_in_count++;
			}
		}
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	if (undone) {
		hc_put_back_print("undoing", &undo, false);
		if (!undo.ok) {
			hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
			    "nor of this one, until the phone restarts\n");
			hc_off();
		}
	}
	if (no != NULL) {
		hc_say("ufs: native: this kernel's list not put in: %s (list %08x:%08x, doorbell %08x, run %08x, HCS %08x; UEFI's "
		    "slot 0 %08x, CDB %02x)\n", no, hi, lo, db, rsr, hcs, uefi_dw0, uefi_upiu[16]);
		return EIO;
	}
	hc_say("ufs: native: transfer list switched from UEFI's %08x:%08x to this kernel's %08x:%08x (doorbell 0, run %u; "
	    "IS %08x, completion %08x; UEFI's slot 0 holds a read: %08x, CDB %02x)\n", hc_loader.uefi_hi,
	    hc_loader.uefi_lo, hi, lo, rsr, hc_is_in, hc_cnr_in, uefi_dw0, uefi_upiu[16]);
	if (prove) {
		int e = hc_prove();

		if (e != 0) {
			ufshc_switch_out("after the failed proof");
			hc_off();
			return e;
		}
		/* with the list in and proven: the GPT is read back (once), and the write gate opens if it is what it should be */
		if (!hc_gate_checked && (hc_gate_asked != GATE_OFF || hc_gpt_only != 0)) {
			hc_gpt_verify();
		}
		if (hc_hipa != 0 && !hc_hipa_done) {
			hc_hipa_test();
		}
	}
	return 0;
}

/* UEFI's list back (the caller holds the loader's mailbox) */
int
ufshc_switch_out(const char *why)
{
	struct hc_put_back_result r;
	uint64_t started;
	boolean_t istate;

	/* what was written is on the flash before this kernel lets go of the controller (UEFI's driver writes next, or the loader) */
	if (hc_in && hc_dirty != 0 && hc_gate_now() != GATE_OFF) {
		int e = ufshc_sync();

		if (e != 0) {
			hc_say("ufs: native: the synchronize before the list goes out failed (%d)\n", e);
		}
	}
	lck_mtx_lock(&hc_lock);
	if (!hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	hc_in = false;                          /* nothing more is rung */
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
	/* what is in flight finishes (whoever waits for it sees it done) */
	for (started = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(started) < 2000000;) {
		IOSleep(1);
	}
	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	hc_put_back(&r);
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	hc_put_back_print(why, &r, false);
	if (!r.ok) {
		hc_lost = true;
		hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
		    "nor of this one, until the phone restarts\n");
		hc_off();
		return EIO;
	}
	return 0;
}

/* this kernel's list is in the controller -- or may be: one not seen to go back counts as in (UEFI's driver must not ring) */
bool
ufshc_list_in(void)
{
	return hc_in || hc_lost;
}

bool
ufshc_available(void)
{
	return hc_usable && !hc_dead && !hc_closed;
}

void
ufshc_set_luns(uint32_t mask)
{
	hc_lun_mask = mask & 0xff;
}

static void
hc_report(const char *when, bool late)
{
	(late ? hc_say_late : hc_say)("ufs: native: %s: %llu reads, %llu errors, %llu bytes, %llu ms waiting (summed over reads), at most %llu "
	    "in flight, %llu refused, list in %llu times and out %llu times, %llu proofs%s\n", when, hc_requests, hc_errors,
	    hc_bytes, hc_wait_us / 1000, hc_most_in_flight, hc_refused, hc_switch_in_count, hc_switch_out_count, hc_proofs,
	    hc_dead ? "; THE PATH IS OFF" : "");
	{
		uint64_t wait_ns, lock_ns;

		absolutetime_to_nanoseconds(hc_slot_wait_ticks, &wait_ns);
		absolutetime_to_nanoseconds(hc_lock_ticks, &lock_ns);
		(late ? hc_say_late : hc_say)("ufs: native: %s: %llu doorbell reads while waiting (%llu a read), %llu waits for a "
		    "free slot (%llu ms), %llu ms taking the slots' lock; reads put in with 1 in flight %llu, 2 %llu, 3-4 %llu, "
		    "5-8 %llu, 9-16 %llu, more %llu\n", when, hc_polls, hc_requests ? hc_polls / hc_requests : 0, hc_slot_waits,
		    wait_ns / 1000000, lock_ns / 1000000, hc_flight_hist[0], hc_flight_hist[1], hc_flight_hist[2],
		    hc_flight_hist[3], hc_flight_hist[4], hc_flight_hist[5]);
		(late ? hc_say_late : hc_say)("ufs: native: %s: waiters spin %u us, then sleep: %llu slept; the poller %llu "
		    "rounds, %llu doorbell reads\n", when, hc_spin_us, hc_sleeps, hc_poller_rounds, hc_poller_polls);
		if (hc_irq_want == 1 || hc_lat_n != 0) {
			uint64_t avg_ns, max_ns;

			absolutetime_to_nanoseconds(hc_lat_n ? hc_lat_ticks / hc_lat_n : 0, &avg_ns);
			absolutetime_to_nanoseconds(hc_lat_max, &max_ns);
			(late ? hc_say_late : hc_say)("ufs: native: %s: %llu commands waited for, %llu us on average, %llu us at most; "
			    "done while spinning %llu, by the interrupt's wake %llu, by a sleep's timeout %llu, by polling %llu; "
			    "interrupts %llu (%llu with nothing to wake), %llu wakes; irq %s\n", when, hc_lat_n, avg_ns / 1000,
			    max_ns / 1000, hc_c_spin, hc_c_irq, hc_c_late, hc_c_poll, hc_irqs, hc_irq_spurious, hc_irq_wakes,
			    hc_irq_want != 1 ? "off" : hc_irq_attached ? "attached" : "not attached");
		}
	}
}

bool
ufshc_irq_armed(void)
{
	return hc_irq_armed;
}

void
ufshc_report(const char *when)
{
	if (hc_usable) {
		hc_report(when, false);
	}
}

/* ---- the probe ---- */

/*
 * What the controller looks like as UEFI left it, and whether this kernel may put a list of its
 * own in (only == true: say so and do not use it).
 */
bool
ufshc_probe(const struct ufshc_loader *loader, bool only)
{
	uint32_t cap, ver, hcs, hce, is, ie, iacr, ahit, base, baseu, db, rsr, cnr, tm_base, tm_baseu, tm_db, tm_rsr;
	uint32_t uefi_dw0 = 0, slots = 31;
	uint8_t uefi_upiu[32] = { 0 };
	uint64_t uefi_pa;
	const char *no = NULL;
	vm_offset_t area;

	if (!hc_whitelist_selftest()) {
		return false;
	}
	hc_loader = *loader;
	/*
	 * ufs_native_buffer=BYTES: each slot's buffer, whole blocks up to 4 MB (default 256 KB).
	 * ufs_native_slots=N: how many slots carry reads, 1 to 31 (default 31).
	 */
	PE_parse_boot_argn("ufs_native_buffer", &hc_slot_buffer, sizeof(hc_slot_buffer));
	if (hc_slot_buffer < BLOCK || hc_slot_buffer > (4u << 20) || hc_slot_buffer % BLOCK) {
		hc_slot_buffer = SLOT_BUFFER_DEFAULT;
	}
	PE_parse_boot_argn("ufs_native_slots", &slots, sizeof(slots));
	if (slots < 1 || slots > SLOTS - 1) {
		slots = SLOTS - 1;
	}
	PE_parse_boot_argn("ufs_native_leave", &hc_leave, sizeof(hc_leave));
	PE_parse_boot_argn("ufs_native_hang", &hc_hang_after, sizeof(hc_hang_after));
	/*
	 * ufs_native_write=0|1|2 (default 2, since 2026-12-12; 0 = no writes, the old read-only driver): 1 the scratch (the last 64 MiB of darwin), 2 the data volume
	 * (darwin's blocks 3145728.. of the partition, up to the scratch: 3129339 blocks; the scratch itself is gate 1's only). Takes effect only once the GPT has been checked
	 * through this driver (the first switch-in); a failed self-test (above) has already shut it.
	 * ufs_native_hipa=1: the test of a buffer above 4 GiB. ufs_native_watch_ms=N: how often the
	 * loader's take_back is looked at during a handover (default 10, 0 never; the watcher runs only with writes asked).
	 * ufs_take_back_ms=N: the look while no handover is pending (default 100; 10 = the old fixed period).
	 */
	{
		uint32_t asked = 2;                     /* (the default: the data volume; the gate still waits for the GPT check) */

		PE_parse_boot_argn("ufs_native_write", &asked, sizeof(asked));
		hc_gate_asked = asked == 1 ? GATE_SCRATCH : asked == 2 ? GATE_DATA : GATE_OFF;
		if (asked > 2) {
			hc_say("ufs: native: ufs_native_write=%u is not 0, 1 or 2: no writes\n", asked);
		}
		if (hc_gate_dead) {
			hc_gate_asked = GATE_OFF;
		}
		hc_gate = GATE_OFF;                     /* (until the GPT check) */
	}
	PE_parse_boot_argn("ufs_native_hipa", &hc_hipa, sizeof(hc_hipa));
	/* ufs_native_gpt=1 (default 0): the GPT check of the writes (hc_gpt_verify: reads of the two headers and tables) run with no writes asked: P0, to see it pass before any gate is opened */
	PE_parse_boot_argn("ufs_native_gpt", &hc_gpt_only, sizeof(hc_gpt_only));
	PE_parse_boot_argn("ufs_native_watch_ms", &hc_watch_ms, sizeof(hc_watch_ms));
	if (hc_watch_ms > 1000) {
		hc_watch_ms = 1000;
	}
	hc_at = loader->hc_pa;
	if (loader->hc_pa == 0 || (loader->hc_pa & 0xfff) || loader->area_pa == 0 || loader->slots != SLOTS || (loader->area_pa & 0x3ff) ||
	    loader->ucd_size < UCD_PRDT + 16 * (hc_slot_buffer / PRD_MAX + 1) || (loader->ucd_offset & 0x7f) ||
	    (loader->ucd_size & 0x7f) || loader->ucd_offset < SLOTS * 32 ||
	    loader->area_size < loader->ucd_offset + SLOTS * loader->ucd_size) {
		hc_say("ufs: native: not used: the loader offers no area for a list (or not one as expected: controller %llx, "
		    "area %llx of %u, command descriptors at %u of %u)\n", loader->hc_pa, loader->area_pa, loader->area_size,
		    loader->ucd_offset, loader->ucd_size);
		return false;
	}
	if (pmap_valid_address(loader->area_pa) || pmap_valid_address(loader->area_pa + loader->area_size - 1)) {
		hc_say("ufs: native: not used: the loader's area %llx is memory this kernel manages\n", loader->area_pa);
		return false;
	}
	hc = ml_io_map(UFSHC_PHYS, UFSHC_SIZE);
	cap = hc_read(UFSHC_CAP);
	ver = hc_read(UFSHC_VER);
	hcs = hc_read(UFSHC_HCS);
	hce = hc_read(UFSHC_HCE);
	is = hc_read(UFSHC_IS);
	ie = hc_read(UFSHC_IE);
	iacr = hc_read(UFSHC_UTRIACR);
	ahit = hc_read(UFSHC_AHIT);
	base = hc_read(UFSHC_UTRLBA);
	baseu = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	cnr = hc_read(UFSHC_UTRLCNR);
	tm_base = hc_read(UFSHC_UTMRLBA);
	tm_baseu = hc_read(UFSHC_UTMRLBAU);
	tm_db = hc_read(UFSHC_UTMRLDBR);
	tm_rsr = hc_read(UFSHC_UTMRLRSR);
	hc_say("ufs: native: controller at %llx: CAP %08x (%u slots, 64-bit %s), VER %08x, HCDDID %08x, HCPMID %08x\n",
	    UFSHC_PHYS, cap, CAP_NUTRS(cap), (cap & CAP_64AS) ? "yes" : "no", ver, hc_read(UFSHC_HCDDID),
	    hc_read(UFSHC_HCPMID));
	hc_say("ufs: native: HCE %08x, HCS %08x, IS %08x, IE %08x, UTRIACR %08x, AHIT %08x\n", hce, hcs, is, ie, iacr, ahit);
	/* P0, read only, said once: what the writes will run on (Qualcomm's HW_VERSION is at 0xE4: major 31:28, minor 27:16, step 15:0) */
	{
		static const char *const scale[] = { "1 us", "10 us", "100 us", "1 ms", "10 ms", "100 ms", "?", "?" };
		uint32_t hw = hc_read(0xe4);

		hc_say("ufs: native: P0: CAP: %u slots (NUTRS), 64-bit addressing %s; VER %u.%u; HW_VERSION %08x (%u.%u.%u)\n",
		    CAP_NUTRS(cap), (cap & CAP_64AS) ? "yes (64AS)" : "NO", (ver >> 8) & 0xf, (ver >> 4) & 0xf, hw, hw >> 28,
		    (hw >> 16) & 0xfff, hw & 0xffff);
		hc_say("ufs: native: P0: AHIT %08x: auto-hibernate %s (timer %u x %s)\n", ahit, (ahit & 0x3ff) != 0 ? "on" : "off",
		    ahit & 0x3ff, scale[(ahit >> 10) & 7]);
	}
	hc_say("ufs: native: transfer list %08x:%08x (the loader's note of UEFI's: %08x:%08x), doorbell %08x, run %08x, "
	    "completion %08x; task management list %08x:%08x, doorbell %08x, run %08x\n", baseu, base, loader->uefi_hi,
	    loader->uefi_lo, db, rsr, cnr, tm_baseu, tm_base, tm_db, tm_rsr);
	uefi_pa = (uint64_t)baseu << 32 | base;

	if ((hce & 1) == 0) {
		no = "the controller is not enabled";
	} else if ((hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY)) {
		no = "no device present or the transfer list not ready";
	} else if ((rsr & 1) == 0) {
		no = "the transfer list is not running";
	} else if (ver < 0x200 || ver >= 0x400) {
		no = "a controller version other than 2.x or 3.x";
	} else if (CAP_NUTRS(cap) < SLOTS) {
		no = "fewer than 32 slots";
	} else if ((cap & CAP_64AS) == 0) {
		no = "no 64-bit addressing";
	} else if (is & IS_FATAL) {
		no = "an error status";
	} else if (base != loader->uefi_lo || baseu != loader->uefi_hi) {
		no = "the transfer list is not the one the loader noted as UEFI's";
	} else if (db != 0) {
		no = "a request in flight";
	} else if (pmap_valid_address(uefi_pa)) {
		no = "UEFI's transfer list is in memory this kernel manages";
	}
	if (no == NULL) {
		/* UEFI's list and command descriptor (the page they are in), not cached here, only read */
		hc_uefi_map_pa = uefi_pa & ~(uint64_t)PAGE_MASK;
		hc_uefi_map_size = PAGE_SIZE;
		hc_uefi_map_va = ml_io_map_unmappable((vm_offset_t)hc_uefi_map_pa, PAGE_SIZE, VM_WIMG_WCOMB);
		hc_uefi_list = (volatile uint32_t *)(hc_uefi_map_va + (uefi_pa - hc_uefi_map_pa));
		hc_say("ufs: native: UEFI's slot 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", hc_uefi_list[0], hc_uefi_list[1],
		    hc_uefi_list[2], hc_uefi_list[3], hc_uefi_list[4], hc_uefi_list[5], hc_uefi_list[6], hc_uefi_list[7]);
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
		hc_say("ufs: native: UEFI's last command: UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x "
		    "%02x %02x\n", uefi_upiu[0], uefi_upiu[1], uefi_upiu[2], uefi_upiu[3], uefi_upiu[16], uefi_upiu[17],
		    uefi_upiu[18], uefi_upiu[19], uefi_upiu[20], uefi_upiu[21], uefi_upiu[22], uefi_upiu[23], uefi_upiu[24],
		    uefi_upiu[25]);
	}
	if (no != NULL) {
		hc_say("ufs: native: not used: %s; the storage is read through the loader\n", no);
		return false;
	}
	if (only) {
		hc_say("ufs: native: as expected; ufs_native=2 asks for no more than this look\n");
		return false;
	}

	/* this kernel's list and command descriptors, in the loader's area; every slot TEST UNIT READY to begin with */
	area = ml_io_map_unmappable((vm_offset_t)(loader->area_pa & ~(uint64_t)PAGE_MASK),
	    (vm_size_t)round_page((loader->area_pa & PAGE_MASK) + loader->area_size), VM_WIMG_WCOMB) +
	    (vm_offset_t)(loader->area_pa & PAGE_MASK);
	hc_list_lo = (uint32_t)loader->area_pa;
	hc_list_hi = (uint32_t)(loader->area_pa >> 32);
	for (uint32_t i = 0; i < SLOTS; i++) {
		struct hc_slot *s = &hc_slots[i];
		struct hc_cmd c;

		s->number = i;
		s->utrd = (volatile uint32_t *)(area + 32 * i);
		s->ucd = (volatile uint32_t *)(area + loader->ucd_offset + i * loader->ucd_size);
		s->ucd_pa = loader->area_pa + loader->ucd_offset + i * loader->ucd_size;
		if (i >= 1 && i <= slots) {
			vm_offset_t data = 0;

			if (kmem_alloc_contig(kernel_map, &data, round_page(hc_slot_buffer), PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				hc_say("ufs: native: not used: no memory for the slots' buffers\n");
				return false;
			}
			s->data = (uint8_t *)data;
			s->data_pa = kvtophys(data);
			FlushPoC_DcacheRegion(data, hc_slot_buffer);
		}
		hc_make_tur(&c, 0, (uint8_t)i);
		if (hc_place(s, &c, 0) != 0) {
			hc_say("ufs: native: not used: slot %u would not take its TEST UNIT READY\n", i);
			return false;
		}
	}
	/*
	 * ufs_native_irq=0|1 (default 1 since 2026-12-12; 0 = polling): 1 takes the controller's interrupt (SPI 265, level) while this kernel's list is in,
	 * IE = UTRCE only, UEFI's IE and UTRIACR put back before the list goes back or the loader is told this kernel is
	 * quiet; a wait then spins ufs_native_spin_us and sleeps until the completion wakes it. 0: every wait polls.
	 */
	PE_parse_boot_argn("ufs_native_irq", &hc_irq_want, sizeof(hc_irq_want));
	/* ufs_native_spin_us=US: with the interrupt on (default), how long a waiter looks at its slot (a WFE between looks) before it sleeps, at most 5000 (default 3; was 50, 200) */
	PE_parse_boot_argn("ufs_native_spin_us", &hc_spin_irq_us, sizeof(hc_spin_irq_us));
	if (hc_spin_irq_us > 5000) {
		hc_spin_irq_us = 5000;
	}
	/* boot-arg ufs_native_spin=US: how long a waiter looks at its slot before it sleeps, at most 5000 (default 40) */
	PE_parse_boot_argn("ufs_native_spin", &hc_spin_us, sizeof(hc_spin_us));
	if (hc_spin_us > 5000) {
		hc_spin_us = 5000;
	}
	{
		thread_t th;

		if (kernel_thread_start(hc_poller, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: native: not used: no poller thread\n");
			return false;
		}
		thread_deallocate(th);
	}
	/*
	 * (only when a write gate is asked for, which is the default: with no gate, nothing is ever written, there
	 * is nothing to synchronize, and the run is left exactly as it was -- no thread waking 100 times
	 * a second; the loader then waits its 3 s for quiet only on the rare way back with this list in)
	 */
	if (hc_loader.quiet != NULL && hc_watch_ms != 0 && hc_gate_asked != GATE_OFF) {
		thread_t th;

		if (kernel_thread_start(hc_watcher, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: native: no watcher thread: the loader will not be told when this kernel is quiet\n");
		} else {
			thread_deallocate(th);
		}
	}
	if (hc_irq_want == 1) {
		kern_return_t kr = KERN_FAILURE;

		if (gic_v3_spi_attach != NULL && gic_v3_spi_mask != NULL && gic_v3_spi_unmask != NULL) {
			kr = gic_v3_spi_attach(UFS_SPI_INTID, false, hc_irq_handler, NULL);
			if (kr == KERN_SUCCESS) {
				gic_v3_spi_mask(UFS_SPI_INTID);         /* (on again only while this kernel's list is in: hc_irq_arm) */
				hc_irq_attached = true;
				/*
				 * irq_e_ufs=0|1 (default 1): the completion interrupt goes to an A55 (hakios_amp_irq_cpu(); irq_e=0 says none),
				 * off the two A76 the UI needs. The line stays masked (a route never enables it); waiters are woken by wakeup()
				 * from the handler wherever it runs, and the doorbell bit alone says done, so ordering does not depend on the CPU.
				 */
				PE_parse_boot_argn("irq_e_ufs", &hc_irq_e, sizeof(hc_irq_e));
				if (hc_irq_e != 0 && hakios_amp_irq_cpu != NULL && gic_v3_spi_route_cpu != NULL) {
					int cpu = hakios_amp_irq_cpu();

					hc_irq_cpu = cpu >= 0 && gic_v3_spi_route_cpu(UFS_SPI_INTID, cpu) ? cpu : -1;
				}
			}
		}
		hc_say("ufs: native: ufs_native_irq=1 (default): SPI 265 (GIC %u) %s (%d); waits spin %u us, then sleep; irq_e_ufs=%u routed to cpu %d (-1: where it attached)\n", UFS_SPI_INTID,
		    hc_irq_attached ? "attached, on only while this kernel's list is in" : "NOT attached: every wait polls", (int)kr,
		    hc_spin_irq_us, hc_irq_e, hc_irq_cpu);
	}
	hc_nslots = slots;
	hc_free = (uint32_t)(((1ULL << (slots + 1)) - 1) & ~1ULL);       /* slots 1..n */
	hc_usable = true;
	hc_say("ufs: native: usable: a list of %u slots at %llx (the loader's), reads in %u of them, %u KB each (the logical units reads may go to are set by board/ufs.c)%s\n",
	    SLOTS, loader->area_pa, slots, hc_slot_buffer >> 10, hc_leave ? "; ufs_native_leave=1: the list is left in "
	    "at the end, for the loader to take back" : "");
	hc_say("ufs: native: writes: ufs_native_write=%d asked (2 is the default), gate %d until the GPT is checked%s; quiet handshake %s\n",
	    hc_gate_asked, hc_gate_now(), hc_gate_dead ? " (shut for good: a self-test failed)" : "",
	    hc_loader.quiet != NULL && hc_watch_ms != 0 && hc_gate_asked != GATE_OFF ? "on" :
	    "off (no writes asked, no quiet word in the page, or ufs_native_watch_ms=0)");
	return true;
}

/*
 * Before the kernel gives the phone back to the loader (loader_return, the other processors
 * already stopped): nothing more is sent, what is in flight is waited for, UEFI's list put back.
 * No locks (a stopped processor may hold one).
 */
void
hakios_ufs_quiesce(void)
{
	struct hc_put_back_result r;

	if (hc_kept_count != 0) {
		hc_say_late("ufs: native: what happened in this run, again:\n");
		for (uint32_t i = hc_kept_count > KEPT_LINES ? hc_kept_count - KEPT_LINES : 0; i < hc_kept_count; i++) {
			const char *line = hc_kept[i % KEPT_LINES];

			hc_say_late("> %s%s", line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "...\n");
		}
	}
	if (!hc_usable) {
		return;
	}
	if (hc_ahit_changed) {
		hc_write(UFSHC_AHIT, hc_ahit_saved);    /* (the loader gets the firmware's setting back) */
		hc_ahit_changed = false;
		hc_say_late("dark_pm periph: ufs: end: AHIT back to %08x\n", hc_ahit_saved);
	}
	hc_closed = true;
	hakios_barrier();
	hc_say_late("ufs: native: at the end: entered with doorbell %08x, %u reads of this kernel's in flight, its list %s\n",
	    hc_read(UFSHC_UTRLDBR), hc_in_flight, hc_in ? "in" : "out");
	if (!hc_in && hc_read(UFSHC_UTRLBA) == hc_loader.uefi_lo && hc_read(UFSHC_UTRLBAU) == hc_loader.uefi_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1)) {
		hc_say_late("ufs: native: at the end: UEFI's list is in (doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_irq_disarm();                        /* (polled from here on: no interrupt bit in what this builds, UEFI's IE back) */
	if (hc_dirty != 0 && hc_gate_now() != GATE_OFF && hc_in && !hc_dead) {
		hc_quiesce_sync();
	}
	hc_in = false;
	if (hc_leave) {
		hc_say_late("ufs: native: at the end: this kernel's list LEFT IN for the loader to take back "
		    "(ufs_native_leave=1; doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_put_back(&r);
	hc_put_back_print("at the end", &r, true);
	hc_report("at the end", true);
}
