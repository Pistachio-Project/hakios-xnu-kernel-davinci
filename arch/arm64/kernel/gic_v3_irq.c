/*
 * Minimal GICv3 support for generic (non-Apple) ARMv8 boards.
 *
 * Open-source XNU has no interrupt controller driver: on Apple hardware that
 * is a kext (AppleInterruptController), and the timer arrives as FIQ. Here
 * everything is a Group 1 IRQ, which is what an EL1 guest gets from a stock
 * hypervisor or from QEMU's virt machine:
 *
 *   - the CPU interface is driven through the ICC_*_EL1 system registers
 *   - the EL1 virtual timer PPI is routed to the kernel's rtclock
 *   - with more than one processor (psci_smp.c), two software-generated
 *     interrupts carry the kernel's signals between them: cpu_signal() and
 *     the order to stop when the system goes back to the boot loader
 *   - a shared peripheral interrupt (SPI, numbers 32 to 1019) is a driver's once it
 *     is attached (gic_v3_spi_attach()): configured, routed to the processor that
 *     attaches it, enabled, and its handler called in interrupt context for each
 *     one that arrives, before it is ended
 *   - any other interrupt that fires is masked (an LPI cannot be, here) and
 *     counted, until a real driver registers a handler for it
 *
 * Every processor has its own CPU interface, redistributor frame and timer,
 * and sets them up for itself (gic_v3_irq_cpu_init(), from PE_init_cpu()).
 *
 * Registers come from the device tree node /arm-io/gic:
 *   reg = <distributor offset, size, redistributor offset, size>
 */
#include <mach/mach_types.h>
#include <kern/debug.h>
#include <kern/startup.h>
#include <kern/simple_lock.h>
#include <os/atomic_private.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>

#if defined(GENERIC_GIC_V3_IRQ)

#define GICD_CTLR               0x0000
#define GICD_CTLR_ENABLE_G1NS   (1u << 1)
#define GICD_CTLR_ARE_NS        (1u << 4)
#define GICD_CTLR_RWP           (1u << 31)
#define GICD_IGROUPR(n)         (0x0080 + 4 * (n))
#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_ICPENDR(n)         (0x0280 + 4 * (n))
#define GICD_ICACTIVER(n)       (0x0380 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0c00 + 4 * (n))
#define GICD_IGRPMODR(n)        (0x0d00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
#define GICD_ICENABLERE(n)      (0x1400 + 4 * (n))  /* the extended SPIs', from GIC_INTID_ESPI_MIN on */
#define GICD_SIZE_LEAST         0x10000     /* every register above lies in the first 64 KB */

#define GICR_FRAME_SIZE         0x20000     /* RD_base + SGI_base per CPU */
#define GICR_TYPER              0x0008
#define GICR_TYPER_LAST         (1u << 4)
#define GICR_TYPER_VLPIS        (1u << 1)   /* GICv4: two more 64 KB frames (VLPI_base, reserved) */
#define GICR_WAKER              0x0014
#define GICR_WAKER_PROCSLEEP    (1u << 1)
#define GICR_WAKER_CHILDASLEEP  (1u << 2)
#define GICR_SGI_BASE           0x10000
#define GICR_IGROUPR0           (GICR_SGI_BASE + 0x0080)
#define GICR_ISENABLER0         (GICR_SGI_BASE + 0x0100)
#define GICR_ICENABLER0         (GICR_SGI_BASE + 0x0180)
#define GICR_ICPENDR0           (GICR_SGI_BASE + 0x0280)
#define GICR_ICACTIVER0         (GICR_SGI_BASE + 0x0380)
#define GICR_IPRIORITYR(n)      (GICR_SGI_BASE + 0x0400 + (n))
#define GICR_IGRPMODR0          (GICR_SGI_BASE + 0x0d00)

#define GIC_SGI_SIGNAL          0           /* cpu_signal(): another processor wants this one's attention */
#define GIC_SGI_STOP            1           /* psci_smp_stop_here(): the system is going back to the boot loader */
#define GIC_INTID_VTIMER_USUAL  27          /* EL1 virtual timer PPI, where the SoC file does not say another */
/*
 * The EL1 virtual timer's PPI: 27 on most phones and in QEMU. Boot-arg vtimer_intid=N for one where the device tree's
 * arm,armv8-timer says otherwise (its third entry, 16 + the number): the Pixel 4a's SM7150 has 19. On a wrong one the
 * kernel runs on until its first timed wait and never wakes from it, without a word. (davinci: the SoC file's
 * platform { timer-intid } says the same; the boot-arg, when given, comes first.)
 */
static TUNABLE(uint32_t, gic_vtimer_intid, "vtimer_intid", 0);
#define GIC_INTID_SPI_MIN       32
#define GIC_INTID_SPURIOUS_MIN  1020
#define GIC_INTID_SPURIOUS_MOST 1023        /* 1020 to 1023 are no interrupt; above them there are others */
#define GIC_INTID_ESPI_MIN      4096        /* extended SPIs (GICv3.1): 4096 to 5119 */
#define GIC_SPI_MOST            48          /* attached at a time */
#define GIC_PRIORITY_DEFAULT    0xa0
/*
 * The EL1 virtual timer's PPI at a higher priority than the rest (the signals between processors, the
 * drivers' interrupts).
 *
 * after the idea of UniXNU ArmCpu 60d4145 ("elevate timer PPI priority": 0x60 for the timer, 0x80 for
 * everything else). With one priority for all, the GIC hands the core whichever pending interrupt has
 * the lowest number first, and a burst of SPIs (storage, USB, the display's vsync) or of signals
 * between the cores is taken before the scheduler's tick and the deadline timers that the UI's frame
 * pacing hangs on; the tick is late by the length of the burst. With the timer at a higher priority
 * the next acknowledge (gic_irq_handler's loop reads ICC_IAR1 until nothing is left) returns the
 * timer first. No nesting comes of it: the handler runs with interrupts masked at the core, and
 * ICC_PMR is 0xff, so only the order of acknowledging changes. (A GIC behind a secure state shows
 * the non-secure world's priorities shifted right by one with the top bit set: 0x60 and 0xa0 stay
 * in the same order, which is all that matters.)
 *
 * Boot-arg timer_prio=N, the timer's priority byte (lower is more urgent; default 0x60, the others
 * are GIC_PRIORITY_DEFAULT = 0xa0). timer_prio=0 keeps the timer at the default, as it was.
 */
static TUNABLE(uint32_t, gic_timer_prio, "timer_prio", 0x60);

static vm_offset_t gicd_base, gicr_base;
/* the EL1 virtual timer's PPI: 27 on most chips; the SoC file's platform { timer-intid } where it is another (SM7150: 19) */
static uint32_t gic_intid_vtimer = GIC_INTID_VTIMER_USUAL;
#define GICD_TYPER              0x0004  /* [4:0] ITLinesNumber: SPIs up to 32 * (N + 1) - 1 */
#define GICD_TYPER_ESPI         (1u << 8)   /* extended SPIs, up to 32 * (ESPI_range [31:27] + 1) + 4095 */
static uint32_t gic_intid_most = 1019;  /* the last INTID the distributor has, from GICD_TYPER */
static uint32_t gic_espi_most;          /* ... and the last extended SPI; 0: it has none */
static vm_size_t   gicr_size;
static vm_offset_t gicr_cpu_base[MAX_CPUS]; /* each processor's redistributor frame */

/*
 * Acknowledged, not yet EOI'd; 0: none. The signal between processors is interrupt 0 and reads
 * as 0 from ICC_IAR1_EL1, hence the mark: without it a core switched off in the middle of that
 * signal (which is where every core but one is during a panic) kept it active, and with the
 * active priority still set in its CPU interface the next kernel on that core saw no interrupt
 * at all.
 */
#define GIC_IAR_TAKEN           (1ULL << 63)
static uint64_t gic_active_iar[MAX_CPUS];
uint64_t        gic_unhandled_count;
uint32_t        gic_last_unhandled;

/*
 * The attached SPIs. A slot is filled before its interrupt is enabled and emptied after it has
 * been disabled and no handler of it runs any more (busy), so the handler path reads the table
 * without a lock.
 */
struct gic_spi {
	uint32_t intid;                     /* 0: a free slot */
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint32_t busy;                      /* handlers of it running now */
	uint64_t count;
	bool     pinned;                    /* a driver routed it itself (gic_v3_spi_route_cpu()): gic_v3_spi_reroute() leaves it */
};
static struct gic_spi gic_spi[GIC_SPI_MOST];
static decl_simple_lock_data(, gic_spi_lock);

void gic_v3_irq_cpu_init(void);
void gic_v3_irq_quiesce(void);
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);
void gic_v3_irq_cpu_shutdown(void);
void gic_v3_irq_signal(uint32_t phys_id);
void gic_v3_irq_signal_stop(uint32_t phys_id);

static inline uint32_t
gic_read32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
gic_write32(vm_offset_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

static void
gic_mask(uint32_t intid)
{
	if (intid < 32) {
		gic_write32(gicr_cpu_base[cpu_number()] + GICR_ICENABLER0, 1u << intid);
	} else if (intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	} else if (intid >= GIC_INTID_ESPI_MIN && intid <= gic_espi_most) {
		gic_write32(gicd_base + GICD_ICENABLERE((intid - GIC_INTID_ESPI_MIN) / 32), 1u << (intid % 32));
	}
	/*
	 * (an extended SPI has registers of its own, which only a distributor that says it has extended SPIs has. An LPI
	 * the firmware left enabled is switched on in a table in memory, not in the distributor: it is only counted.)
	 */
}

/*
 * A software-generated interrupt for the processor with that MPIDR (its two
 * low affinity fields, as in the device tree's "reg").
 * ICC_SGI1R_EL1: Aff1 in [23:16], the interrupt in [27:24], and in [15:0] a
 * bit for every Aff0 addressed within the range of sixteen RS in [47:44] says.
 */
static void
gic_send_sgi(uint32_t phys_id, uint32_t sgi)
{
	uint64_t aff0 = phys_id & 0xff, aff1 = (phys_id >> 8) & 0xff, aff2 = (phys_id >> 16) & 0xff;

	/* (Aff2 in [39:32]: cluster affinity level 2) */
	/* (an Aff0 of 16 or more: its range of sixteen in RS, else the signal goes to another core, or to none) */
	__builtin_arm_wsr64("ICC_SGI1R_EL1", ((aff0 >> 4) << 44) | ((uint64_t)sgi << 24) | (aff2 << 32) | (aff1 << 16) |
	    (1ULL << (aff0 & 15)));
	__builtin_arm_isb(ISB_SY);
}

/* The platform's half of cpu_signal(): interrupt that processor (GenericARMCPU::signalCPU()). */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_SIGNAL);
}

void
gic_v3_irq_signal_stop(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_STOP);
}

/* An SPI that a driver has attached: its handler called. false: nobody has it. */
static bool
gic_spi_handle(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];

		if (os_atomic_load(&spi->intid, acquire) == intid) {
			/*
			 * (sequentially consistent, as gic_v3_spi_detach()'s two: each side writes one word and then
			 * reads the other's, and with acquire and release alone both reads may come before the other
			 * side's write -- the handler called after detach has returned)
			 */
			os_atomic_inc(&spi->busy, seq_cst);
			if (os_atomic_load(&spi->intid, seq_cst) == intid) {
				spi->count++;
				spi->handler(spi->context, intid);
			}
			os_atomic_dec(&spi->busy, release);
			return true;
		}
	}
	return false;
}

static void
gic_distributor_settle(void)
{
	while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		/* wait for the change to take effect */
	}
}

/*
 * The SPI gic_v3_spi_reroute() is moving (0: none) and what a driver did to it meanwhile (GIC_MOVE_*): the move masks the
 * line and enables it again, and a driver's mask in between (its handler on the old processor, its thread disarming)
 * must not be undone by that -- the move masks it again after (gic_spi_route_locked()).
 */
#define GIC_MOVE_NONE   0u
#define GIC_MOVE_MASKED 1u
#define GIC_MOVE_ON     2u
static uint32_t gic_moving, gic_moving_done;

static inline void
gic_move_note(uint32_t intid, uint32_t what)
{
	if (os_atomic_load(&gic_moving, seq_cst) == intid) {
		os_atomic_store(&gic_moving_done, what, seq_cst);
	}
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		gic_distributor_settle();
		gic_move_note(intid, GIC_MOVE_MASKED);
	}
}

/* for a driver's debug line: enable, pending, active, config (2 bits), group and the route of an SPI */
void
gic_v3_spi_state(uint32_t intid, uint32_t *flags, uint64_t *route)
{
	uint32_t b = 1u << (intid % 32);

	*flags = 0;
	*route = 0;
	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN) {
		return;
	}
	*flags = (gic_read32(gicd_base + GICD_ISENABLER(intid / 32)) & b ? 1 : 0) | (gic_read32(gicd_base + 0x200 + 4 * (intid / 32)) & b ? 2 : 0) |
	    (gic_read32(gicd_base + 0x300 + 4 * (intid / 32)) & b ? 4 : 0) | (gic_read32(gicd_base + 0x080 + 4 * (intid / 32)) & b ? 8 : 0) |
	    ((gic_read32(gicd_base + GICD_ICFGR(intid / 16)) >> (intid % 16 * 2) & 3) << 4);
	*route = *(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid));
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
		gic_move_note(intid, GIC_MOVE_ON);
	}
}

/*
 * A driver takes an SPI: edge- or level-triggered, Group 1, the default priority, routed to the
 * processor this runs on, and enabled. The handler runs in interrupt context, with interrupts off,
 * before the interrupt is ended; for a level-triggered one it has to quiet the source or mask the
 * interrupt (gic_v3_spi_mask()). Thread context.
 */
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	struct gic_spi *slot = NULL;
	uint32_t config;

	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN || intid > gic_intid_most ||
	    handler == NULL) {
		return KERN_INVALID_ARGUMENT;   /* (past the distributor's lines: never raised, and its registers ignore writes) */
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			simple_unlock(&gic_spi_lock);
			return KERN_NAME_EXISTS;
		}
		if (slot == NULL && gic_spi[i].intid == 0 && gic_spi[i].busy == 0) {
			slot = &gic_spi[i];
		}
	}
	if (slot == NULL) {
		simple_unlock(&gic_spi_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;
	slot->pinned = false;
	os_atomic_store(&slot->intid, intid, release);

	/*
	 * (the group, its mode and the trigger are bits in words that 32, or 16, interrupts share: read, changed and written
	 * back under the lock, so that two drivers attaching at once on two processors do not undo each other's)
	 */
	gic_v3_spi_mask(intid);
	gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_ICACTIVER(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGROUPR(intid / 32), gic_read32(gicd_base + GICD_IGROUPR(intid / 32)) | 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGRPMODR(intid / 32), gic_read32(gicd_base + GICD_IGRPMODR(intid / 32)) & ~(1u << (intid % 32)));
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = GIC_PRIORITY_DEFAULT;
	config = gic_read32(gicd_base + GICD_ICFGR(intid / 16)) & ~(3u << (intid % 16 * 2));
	gic_write32(gicd_base + GICD_ICFGR(intid / 16), config | (edge ? 2u : 0u) << (intid % 16 * 2));
	/* GICD_IROUTER: Aff3 in [39:32], Aff2.Aff1.Aff0 in [23:0]; bit 31 (any processor) clear */
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = (mpidr & 0xff00000000ull) | (mpidr & 0xffffff);
	simple_unlock(&gic_spi_lock);
	gic_distributor_settle();
	gic_v3_spi_unmask(intid);
	return KERN_SUCCESS;
}

static inline bool
gic_spi_enabled(uint32_t intid)
{
	return (gic_read32(gicd_base + GICD_ISENABLER(intid / 32)) & (1u << (intid % 32))) != 0;
}

/*
 * (gic_spi_lock held, the SPI attached) points the route at `route` (Aff3 left as it is: one cluster set) with the line masked
 * meanwhile. Drivers mask and unmask their lines without this lock (handlers, threads), so the enable state read here may
 * change under the move: a driver's mask in the window is kept (masked again after), a driver's unmask is not lost (the
 * line ends enabled). `only_enabled`: a line masked now is left alone (gic_v3_spi_reroute(): it is moved at a later pass,
 * when it is on; a masked line may be a driver's arming in progress, and a move then could leave it masked for good).
 */
static bool
gic_spi_route_locked(uint32_t intid, uint64_t route, bool only_enabled)
{
	bool was_enabled;
	uint32_t done;

	os_atomic_store(&gic_moving_done, GIC_MOVE_NONE, seq_cst);
	os_atomic_store(&gic_moving, intid, seq_cst);
	was_enabled = gic_spi_enabled(intid);
	if (only_enabled && !was_enabled) {
		os_atomic_store(&gic_moving, 0, seq_cst);
		return false;
	}
	gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));        /* (not gic_v3_spi_mask(): not a driver's wish) */
	gic_distributor_settle();
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = route;
	gic_distributor_settle();
	done = os_atomic_load(&gic_moving_done, seq_cst);
	if ((was_enabled && done != GIC_MOVE_MASKED) || done == GIC_MOVE_ON) {
		gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	}
	os_atomic_store(&gic_moving, 0, seq_cst);
	if (os_atomic_load(&gic_moving_done, seq_cst) == GIC_MOVE_MASKED) {
		/* (a driver's mask that landed between the enable above and the end of the move) */
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		gic_distributor_settle();
	}
	return true;
}

/*
 * Routes an attached SPI to processor `cpu` instead of the one that attached it (for the interrupts of the radio and the like,
 * which belong on an A55; call it right after the attach, it leaves the line enabled: hakios_amp_irq_cpu() of osfmk/kern/hakios_amp.c says which, boot-arg irq_e=0: none). Masked while the
 * route changes. False when the processor is not known or the line is not attached.
 */
bool gic_v3_spi_route_cpu(uint32_t intid, int cpu);
bool
gic_v3_spi_route_cpu(uint32_t intid, int cpu)
{
	cpu_data_t *cdp;
	bool ok = false;

	if (gicd_base == 0 || cpu < 0 || cpu > ml_get_max_cpu_number() || intid < GIC_INTID_SPI_MIN || intid > gic_intid_most ||
	    (cdp = cpu_datap(cpu)) == NULL) {
		return false;
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);       /* (against attach and detach of the table's slots, and another route) */
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			(void)gic_spi_route_locked(intid, cdp->cpu_phys_id & 0xffffff, false);
			gic_spi[i].pinned = true;
			ok = true;
			break;
		}
	}
	simple_unlock(&gic_spi_lock);
	return ok;
}

/*
 * Moves every attached SPI that no driver pinned (gic_v3_spi_route_cpu() pins) to the processor pick(intid) names (-1: leave
 * it), when it is not there already: for the device interrupts that belong on the A55 cores (hakios_amp_irq_pick()). Callable
 * again and again (cheap: one register read per interrupt; the amp thread does it every 500 ms, the drivers attach at their own
 * times). At most `max` moves are recorded in moved[] / to[] (the interrupt, the logical processor); returns how many were made.
 * The line is masked while its route changes and enabled again if it was (a level-triggered one still asserted is taken at
 * the new processor, an edge latched while masked too); a handler running on the old processor finishes there.
 * IROUTER, GICv3: Aff3 [39:32], Aff2.Aff1.Aff0 [23:0], bit 31 (any processor) clear, as at the attach.
 */
unsigned gic_v3_spi_reroute(int (*pick)(uint32_t intid), uint32_t *moved, int *to, unsigned max);
unsigned
gic_v3_spi_reroute(int (*pick)(uint32_t intid), uint32_t *moved, int *to, unsigned max)
{
	unsigned n = 0;

	if (gicd_base == 0) {
		return 0;
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t id = gic_spi[i].intid;
		int cpu;
		cpu_data_t *cdp;
		uint64_t route;

		if (id == 0 || gic_spi[i].pinned || (cpu = pick(id)) < 0 || cpu > ml_get_max_cpu_number() ||
		    (cdp = cpu_datap(cpu)) == NULL) {
			continue;
		}
		route = cdp->cpu_phys_id & 0xffffff;
		if ((*(volatile uint64_t *)(gicd_base + GICD_IROUTER(id)) & 0xffffff) == route) {
			continue;
		}
		if (!gic_spi_route_locked(id, route, true)) {
			continue;
		}
		if (n < max) {
			moved[n] = id;
			to[n] = cpu;
		}
		n++;
	}
	simple_unlock(&gic_spi_lock);
	return n < max ? n : max;
}

/* ... and gives it back: disabled, nothing pending, and no handler of it running when this returns. */
void
gic_v3_spi_detach(uint32_t intid)
{
	gic_v3_spi_mask(intid);
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			os_atomic_store(&gic_spi[i].intid, 0, seq_cst);
			while (os_atomic_load(&gic_spi[i].busy, seq_cst) != 0) {
				/* a handler of it on another processor is finishing */
			}
		}
	}
}

/* How many have arrived since it was attached. */
uint64_t
gic_v3_spi_count(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			return gic_spi[i].count;
		}
	}
	return 0;
}

/*
 * For the amp= statistics ("amp: spis"): the n-th attached interrupt, its count so far and the logical number of the processor it is routed to (the out parameter is still called aff0)
 * (attach routes it to the processor the attaching thread ran on). False past the last.
 */
bool gic_v3_spi_info(unsigned int n, uint32_t *intid, uint64_t *count, uint32_t *aff0);
bool
gic_v3_spi_info(unsigned int n, uint32_t *intid, uint64_t *count, uint32_t *aff0)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t id = gic_spi[i].intid;

		if (id != 0 && n-- == 0) {
			*intid = id;
			*count = gic_spi[i].count;
			/* (not Aff0: on a DynamIQ cluster, the Kryo 470's, that is 0 for every core, the core number is in Aff1: the logical processor) */
			const uint64_t route = *(volatile uint64_t *)(gicd_base + GICD_IROUTER(id)) & 0xffffff;

			*aff0 = (uint32_t)(route & 0xff);
			for (int cpu = 0; cpu <= ml_get_max_cpu_number(); cpu++) {
				cpu_data_t *cdp = cpu_datap(cpu);

				if (cdp != NULL && (cdp->cpu_phys_id & 0xffffff) == route) {
					*aff0 = (uint32_t)cpu;
					break;
				}
			}
			return true;
		}
	}
	return false;
}

static void
gic_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	int cpu = cpu_number();

	for (;;) {
		uint64_t iar = __builtin_arm_rsr64("ICC_IAR1_EL1");
		uint32_t intid = (uint32_t)(iar & 0xffffff);

		/*
		 * (only 1020 to 1023 mean there is nothing to take: an extended SPI or an LPI above them has
		 * been acknowledged like any other interrupt, and left without its end it would hold off
		 * everything of its priority and below -- the timer and the signals between processors)
		 */
		if (intid >= GIC_INTID_SPURIOUS_MIN && intid <= GIC_INTID_SPURIOUS_MOST) {
			break;
		}
		gic_active_iar[cpu] = iar | GIC_IAR_TAKEN;

		if (intid == gic_intid_vtimer) {
			/* same sequence as the FIQ path in sleh_fiq() */
			getCpuDatap()->cpu_decrementer = -1; /* Large */
			rtclock_intr(TRUE);
		} else if (intid == GIC_SGI_SIGNAL) {
			cpu_signal_handler();
		} else if (intid == GIC_SGI_STOP) {
			/* comes back only if nobody has in fact asked for that */
			psci_smp_stop_here();
		} else if (intid >= GIC_INTID_SPI_MIN && gic_spi_handle(intid)) {
			/* a driver's */
		} else {
			/* nobody owns this interrupt yet: keep it from storming */
			gic_mask(intid);
			gic_unhandled_count++;
			gic_last_unhandled = intid;
		}

		__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * Leave the controller in a state another environment can take over from:
 * finish any interrupt that this processor acknowledged but did not complete.
 * Used when control goes back to the boot loader (see loader_return.c), and
 * by a processor that is about to be switched off for that (psci_smp.c).
 */
void
gic_v3_irq_quiesce(void)
{
	int cpu;

	if (gicd_base == 0) {
		return;         /* as early as this there is no interrupt, nor a cpu number to ask for */
	}
	cpu = cpu_number();
	/* (what drivers had of the shared interrupts goes with this kernel: none of them may fire under the loader) */
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t intid = gic_spi[i].intid;

		if (intid != 0) {
			gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		}
	}
	if (gic_active_iar[cpu] != 0) {
		__builtin_arm_wsr64("ICC_EOIR1_EL1", gic_active_iar[cpu] & ~GIC_IAR_TAKEN);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * This processor is leaving for good: the firmware is about to be asked to switch it off
 * (psci_smp_cpu_off(), and the boot processor in the loader's stub when the kernel has a core of
 * its own). Nothing may be left that could interrupt it. The redistributor outlives the core, and
 * so does what is pending in it: the "stop" signal that reached a core whose interrupts were off
 * (every core is in that state while another one panics), or its timer. A core asked to go with
 * an interrupt pending and the CPU interface still passing it on does not go cleanly, and the
 * next kernel that is started on it hangs.
 */
void
gic_v3_irq_cpu_shutdown(void)
{
	vm_offset_t gicr;

	if (gicd_base == 0) {
		return;
	}
	gic_v3_irq_quiesce();
	gicr = gicr_cpu_base[cpu_number()];
	if (gicr != 0) {
		gic_write32(gicr + GICR_ICENABLER0, 0xffffffffu);
		gic_write32(gicr + GICR_ICPENDR0, 0xffffffffu);
		gic_write32(gicr + GICR_ICACTIVER0, 0xffffffffu);
	}
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 0);
	__builtin_arm_isb(ISB_SY);
}

/* the distance between redistributors when the device tree gives one (redistributor-stride), else 0 */
static uint64_t gicr_stride;

static vm_offset_t
gic_find_redistributor(void)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	/* GICR_TYPER[63:32] packs Aff3.Aff2.Aff1.Aff0 */
	uint32_t affinity = (uint32_t)(((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff));

	/* (by the distance from the start: a sum of addresses could wrap around) */
	for (vm_size_t at = 0; gicr_size >= GICR_FRAME_SIZE && at <= gicr_size - GICR_FRAME_SIZE;) {
		uint64_t typer = *(volatile uint64_t *)(gicr_base + at + GICR_TYPER);
		vm_size_t step;

		if ((uint32_t)(typer >> 32) == affinity) {
			return gicr_base + at;
		}
		if (typer & GICR_TYPER_LAST) {
			break;
		}
		step = gicr_stride ? gicr_stride : (typer & GICR_TYPER_VLPIS) ? 2 * GICR_FRAME_SIZE : GICR_FRAME_SIZE;
		if (step > gicr_size - at) {
			break;
		}
		at += step;
	}
	panic("gic: no redistributor for MPIDR 0x%llx", mpidr);
}

/* Per-CPU bring-up: every processor calls this for itself, the boot processor first. */
void
gic_v3_irq_cpu_init(void)
{
	int cpu = cpu_number();
	vm_offset_t gicr;
	uint32_t mine;

	/*
	 * (the device tree's node is read once, by the boot processor; the rest is done every time a
	 * processor comes up, also one that the firmware switched off (gic_v3_irq_cpu_shutdown()) and
	 * has started again: its CPU interface and its redistributor were left with everything off)
	 */
	if (gicd_base == 0) {
		DTEntry entry;
		void const *prop;
		unsigned int prop_size;

		if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
		    SecureDTGetProperty(entry, "reg", &prop, &prop_size) != kSuccess ||
		    prop_size < 4 * sizeof(uint64_t)) {
			panic("gic: no usable /arm-io/gic node in the device tree");
		}
		uint64_t const *reg = prop;
		uint64_t soc_base = pe_arm_get_soc_base_phys(), gicd_phys, gicr_phys, end;

		/*
		 * (a distributor smaller than its registers, or a place that wraps around, is refused rather than
		 * written past; a stride that is not a whole number of 64 KB frames, at least the two every
		 * redistributor has, would have the walk read in the middle of frames: it is not used)
		 */
		if (reg[1] < GICD_SIZE_LEAST || __builtin_add_overflow(soc_base, reg[0], &gicd_phys) ||
		    __builtin_add_overflow(gicd_phys, reg[1], &end) || __builtin_add_overflow(soc_base, reg[2], &gicr_phys) ||
		    __builtin_add_overflow(gicr_phys, reg[3], &end)) {
			panic("gic: the device tree's /arm-io/gic reg is unusable: distributor 0x%llx size 0x%llx, "
			    "redistributors 0x%llx size 0x%llx", reg[0], reg[1], reg[2], reg[3]);
		}
		simple_lock_init(&gic_spi_lock, 0);
		gicd_base = ml_io_map(gicd_phys, reg[1]);
		gicr_base = ml_io_map(gicr_phys, reg[3]);
		gicr_size = reg[3];
		if (SecureDTGetProperty(entry, "redistributor-stride", &prop, &prop_size) == kSuccess &&
		    prop_size >= sizeof(uint64_t)) {
			uint64_t stride = *(uint64_t const *)prop;

			if (stride == 0 || (stride % 0x10000 == 0 && stride >= GICR_FRAME_SIZE)) {
				gicr_stride = stride;
			} else {
				kprintf("gic: redistributor-stride 0x%llx is not a multiple of 64 KB of at least 128 KB: not used\n",
				    stride);
			}
		}
		if (gicd_base == 0 || gicr_base == 0) {
			panic("gic: cannot map the distributor/redistributor");
		}
		if (SecureDTGetProperty(entry, "timer-intid", &prop, &prop_size) == kSuccess && prop_size >= sizeof(uint32_t)) {
			uint32_t intid = *(uint32_t const *)prop;

			if (intid >= 16 && intid < GIC_INTID_SPI_MIN) {
				gic_intid_vtimer = intid;
			} else {
				kprintf("gic: timer-intid %u is not a PPI (16-31): the usual %u is used\n", intid,
				    GIC_INTID_VTIMER_USUAL);
			}
		}
		if (gic_vtimer_intid >= 16 && gic_vtimer_intid < GIC_INTID_SPI_MIN) {
			gic_intid_vtimer = gic_vtimer_intid;            /* boot-arg vtimer_intid= */
		}
		{
			uint32_t typer = gic_read32(gicd_base + GICD_TYPER), lines = typer & 0x1f, most = 32 * (lines + 1) - 1;

			gic_intid_most = most < GIC_INTID_SPURIOUS_MIN - 1 ? most : GIC_INTID_SPURIOUS_MIN - 1;
			if (typer & GICD_TYPER_ESPI) {
				gic_espi_most = GIC_INTID_ESPI_MIN - 1 + 32 * ((typer >> 27) + 1);
			}
		}
	}

	/* (after the device tree was read: timer-intid may have moved the timer's PPI) */
	mine = 1u << gic_intid_vtimer;

	/* System-register CPU interface */
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | 1);
	__builtin_arm_isb(ISB_SY);

	/* (where its redistributor is does not change: looked for once) */
	if (gicr_cpu_base[cpu] == 0) {
		gicr_cpu_base[cpu] = gic_find_redistributor();
	}
	gicr = gicr_cpu_base[cpu];

	uint32_t waker = gic_read32(gicr + GICR_WAKER);
	if (waker & (GICR_WAKER_PROCSLEEP | GICR_WAKER_CHILDASLEEP)) {
		gic_write32(gicr + GICR_WAKER, waker & ~GICR_WAKER_PROCSLEEP);
		while (gic_read32(gicr + GICR_WAKER) & GICR_WAKER_CHILDASLEEP) {
			/* spin until the redistributor is awake */
		}
	}

	/*
	 * The interrupts between processors, where there is more than one. A core that an earlier
	 * kernel switched off in the middle of one (a return to the boot loader, started again
	 * since) may still have it marked active, and would then never see another.
	 */
	if (ml_get_cpu_count() > 1) {
		uint32_t sgis = (1u << GIC_SGI_SIGNAL) | (1u << GIC_SGI_STOP);

		gic_write32(gicr + GICR_ICACTIVER0, sgis);
		gic_write32(gicr + GICR_ICPENDR0, sgis);        /* ... or one that it never took */
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_SIGNAL)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_STOP)) = GIC_PRIORITY_DEFAULT;
		mine |= sgis;
	}

	/* Virtual timer PPI (and those): Group 1 (IRQ), default priority (the timer's own: timer_prio), enabled */
	gic_write32(gicr + GICR_IGROUPR0, gic_read32(gicr + GICR_IGROUPR0) | mine);
	gic_write32(gicr + GICR_IGRPMODR0, gic_read32(gicr + GICR_IGRPMODR0) & ~mine);
	*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(gic_intid_vtimer)) =
	    (gic_timer_prio != 0 && gic_timer_prio < 0x100) ? (uint8_t)gic_timer_prio : GIC_PRIORITY_DEFAULT;
	gic_write32(gicr + GICR_ISENABLER0, mine);

	/* Distributor: affinity routing, Group 1 enabled (normally already so) */
	uint32_t ctlr = gic_read32(gicd_base + GICD_CTLR);
	if ((ctlr & (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) != (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) {
		gic_write32(gicd_base + GICD_CTLR, ctlr | GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS);
		while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
			/* wait for the write to take effect */
		}
	}

	/*
	 * CPU interface: accept all priorities, no preemption grouping, Group 1 on. And no priority
	 * active: a core that the firmware switches off and on again need not lose that, and a
	 * kernel that left in the middle of an interrupt without ending it would leave this one
	 * waiting for an end that never comes.
	 */
	__builtin_arm_wsr64("ICC_AP1R0_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);

	ml_install_interrupt_handler(NULL, 0, NULL, gic_irq_handler, NULL);
	kprintf("gic: v3, distributor %p, cpu %d's redistributor %p, virtual timer on PPI %d\n",
	    (void *)gicd_base, cpu, (void *)gicr, gic_intid_vtimer);
}

#endif /* GENERIC_GIC_V3_IRQ */
