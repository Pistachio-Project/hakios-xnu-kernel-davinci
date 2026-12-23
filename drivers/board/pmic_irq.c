/*
 * The PMICs' interrupts: the SPMI arbiter's one line to this system, shared by the drivers of the peripherals behind it
 * (the keys, board/buttons.c; the ADC's end of conversion, board/pmic_adc.c). Arbiter version 5.
 *
 * As Android has it (drivers/spmi/spmi-pmic-arb.c of the Mi 9T's kernel; its device tree: "periph_irq" = GIC_SPI 481, a
 * level line, no PDC pin between). Proven on the phone: 11 presses of the power key gave 22 interrupts (run 200935).
 *   arbiter, this system's write channel of the peripheral:
 *     0x100 ACC_ENABLE bit 0 the peripheral may raise the line, 0x104 IRQ_STATUS which of its bits did, 0x108 IRQ_CLEAR
 *   peripheral: 0x11 SET_TYPE (1: edge), 0x12 / 0x13 POLARITY_HIGH / _LOW (rising / falling), 0x14 LATCHED_CLR,
 *     0x15 EN_SET, 0x16 EN_CLR
 *
 * What is different from Android's: it clears the peripheral's latch in the interrupt handler. That takes a transfer on the
 * bus, a busy wait under a spin lock threads hold too, so here the handler touches the arbiter only: it clears the status,
 * shuts that one source (ACC_ENABLE 0) and wakes the driver's thread, which opens it, clears the latch and then reads the
 * peripheral. In this order an edge is never lost: one before the latch is cleared is seen by the read, one after it raises
 * the line again. A source that keeps firing costs a thread's turn each time, never a processor caught in the handler.
 *
 * shortcut: a line raised by a peripheral nobody here listens to is counted, not cleared (Android clears it, from the table of
 * owners in the "intr" block); UNCLAIMED_MAX in a row and the line is masked, and the drivers look by themselves as they
 * do without it. None has been seen; read that block if one ever is.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>        /* hakios_spmi_lock() */
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

HAKIOS_DEFINE_SAY(true)

#include "mmio.h"
#include "pmic_irq.h"

#define ARB_IRQ_SPI             481
#define ARB_IRQ_INTID           (ARB_IRQ_SPI + 32)
#define ARB_ACC_ENABLE          0x100
#define ARB_IRQ_STATUS          0x104
#define ARB_IRQ_CLEAR           0x108
#define INT_SET_TYPE            0x11            /* ... and the two polarities after it */
#define INT_LATCHED_CLR         0x14
#define INT_EN_SET              0x15
#define INT_EN_CLR              0x16
#define SOURCES                 8
#define UNCLAIMED_MAX           200

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);

static LCK_GRP_DECLARE(pmic_irq_grp, "hakios-pmic-irq");
static LCK_MTX_DECLARE(pmic_irq_lock, &pmic_irq_grp);    /* the setting up: a driver at a time */
static struct hakios_pmic_irq *sources[SOURCES];
static volatile uint32_t nsources;
static bool attached;
static uint32_t unclaimed;              /* in a row (the handler's own) */
static volatile uint32_t line_dead;     /* 1: masked for good, 2: and said */

static void
pmic_irq_handler(__unused void *context, uint32_t intid)
{
	const uint32_t n = __atomic_load_n(&nsources, __ATOMIC_ACQUIRE);
	bool claimed = false;

	for (uint32_t i = 0; i < n; i++) {
		struct hakios_pmic_irq *s = sources[i];
		uint32_t status = rd(s->chan + ARB_IRQ_STATUS) & 0xff;

		if (status == 0) {
			continue;
		}
		wr(s->chan + ARB_IRQ_CLEAR, status);
		if (!(status & s->mask) || !__atomic_load_n(&s->armed, __ATOMIC_ACQUIRE)) {
			continue;
		}
		__atomic_store_n(&s->armed, 0, __ATOMIC_RELEASE);
		wr(s->chan + ARB_ACC_ENABLE, 0);
		(void)rd(s->chan + ARB_IRQ_STATUS);     /* (both have reached the arbiter before the line is looked at again) */
		s->count++;
		__atomic_store_n(&s->came, 1, __ATOMIC_SEQ_CST);
		thread_wakeup((event_t)s->event);
		claimed = true;
	}
	if (claimed) {
		unclaimed = 0;
	} else if (++unclaimed >= UNCLAIMED_MAX) {
		gic_v3_spi_mask(intid);
		__atomic_store_n(&line_dead, 1, __ATOMIC_RELEASE);
	}
}

static const char *
put(const struct hakios_pmic_irq *irq, uint8_t reg, uint8_t value)
{
	const char *problem;

	hakios_spmi_lock();
	problem = hakios_spmi_write(irq->chan, reg, value);
	hakios_spmi_unlock();
	return problem;
}

/* the source open again and its latch cleared, in this order (see above) */
static void
rearm(struct hakios_pmic_irq *irq)
{
	__atomic_store_n(&irq->armed, 1, __ATOMIC_RELEASE);
	wr(irq->chan + ARB_ACC_ENABLE, 1);
	if (put(irq, INT_LATCHED_CLR, irq->mask) != NULL) {
		(void)put(irq, INT_LATCHED_CLR, irq->mask);     /* (a dropped transfer: once more, or no edge would come again) */
	}
}

const char *
hakios_pmic_irq_on(struct hakios_pmic_irq *irq, const struct hakios_spmi *arb, uint32_t channel)
{
	const char *problem = NULL;
	uint8_t t[3];

	if (arb->version < ARB_VERSION_5 || arb->version >= ARB_VERSION_7) {
		return "the arbiter is not of version 5";
	}
	if (hakios_spmi_channel_owner(arb, channel) != arb->system || !(hakios_spmi_channel_map(arb, channel) & ARB_CHANNEL_INTERRUPTS)) {
		return "the peripheral's channel, or its interrupts, are another system's";
	}
	if (irq->chan == 0 && (irq->chan = hakios_spmi_map_write(arb, channel)) == 0) {
		return "the SoC file does not say where the write channels are";
	}
	lck_mtx_lock(&pmic_irq_lock);
	if (nsources == SOURCES) {
		problem = "too many sources";
		goto out;
	}
	if (!attached) {
		if (gic_v3_spi_attach(ARB_IRQ_INTID, false, pmic_irq_handler, NULL) != KERN_SUCCESS) {
			problem = "the arbiter's interrupt could not be taken";
			goto out;
		}
		attached = true;
	}
	hakios_spmi_lock();
	problem = hakios_spmi_read(hakios_spmi_observer(arb, channel), INT_SET_TYPE, t, 3);
	hakios_spmi_unlock();
	/* (read, changed and written back: the other bits of these registers are somebody else's) */
	if (problem != NULL || (problem = put(irq, INT_SET_TYPE, t[0] | irq->mask)) != NULL ||
	    (problem = put(irq, INT_SET_TYPE + 1, (uint8_t)((t[1] & ~irq->mask) | irq->rising))) != NULL ||
	    (problem = put(irq, INT_SET_TYPE + 2, (uint8_t)((t[2] & ~irq->mask) | irq->falling))) != NULL ||
	    (problem = put(irq, INT_LATCHED_CLR, irq->mask)) != NULL) {
		goto out;
	}
	wr(irq->chan + ARB_IRQ_CLEAR, irq->mask);
	irq->came = 0;
	__atomic_store_n(&irq->armed, 1, __ATOMIC_RELEASE);
	sources[nsources] = irq;
	__atomic_store_n(&nsources, nsources + 1, __ATOMIC_RELEASE);
	wr(irq->chan + ARB_ACC_ENABLE, 1);
	if ((problem = put(irq, INT_EN_SET, irq->mask)) != NULL) {
		__atomic_store_n(&irq->armed, 0, __ATOMIC_RELEASE);
		(void)put(irq, INT_EN_CLR, irq->mask);
	}
out:
	lck_mtx_unlock(&pmic_irq_lock);
	return problem;
}

void
hakios_pmic_irq_off(struct hakios_pmic_irq *irq)
{
	if (irq->chan == 0) {
		return;
	}
	(void)put(irq, INT_EN_CLR, irq->mask);
	(void)put(irq, INT_LATCHED_CLR, irq->mask);
	__atomic_store_n(&irq->armed, 0, __ATOMIC_RELEASE);
	wr(irq->chan + ARB_IRQ_CLEAR, irq->mask);
}

bool
hakios_pmic_irq_wait(struct hakios_pmic_irq *const *irqs, unsigned n, uint32_t ms)
{
	uint32_t dead = 1;
	bool any = false;

	if (ms != 0) {
		assert_wait_timeout((event_t)irqs[0]->event, THREAD_UNINT, ms * 1000, NSEC_PER_USEC);
		for (unsigned i = 0; i < n; i++) {
			any = any || __atomic_load_n(&irqs[i]->came, __ATOMIC_SEQ_CST) != 0;
		}
		if (any) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
		any = false;
	}
	for (unsigned i = 0; i < n; i++) {
		if (__atomic_exchange_n(&irqs[i]->came, 0, __ATOMIC_SEQ_CST) != 0) {
			rearm(irqs[i]);
			any = true;
		}
	}
	if (__atomic_compare_exchange_n(&line_dead, &dead, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		say("pmic_irq: the arbiter's interrupt (SPI %u) came %u times in a row from nobody known: masked, the drivers look by themselves\n",
		    ARB_IRQ_SPI, UNCLAIMED_MAX);
	}
	return any;
}
