/*
 * The PMICs' interrupts, which reach this system through the SPMI arbiter's one line (board/pmic_irq.c). A driver has one
 * `struct hakios_pmic_irq' for each peripheral it listens to, and one thread that waits for one or several of them.
 */
#ifndef HAKIOS_PMIC_IRQ_H
#define HAKIOS_PMIC_IRQ_H

#include "spmi.h"

struct hakios_pmic_irq {
	const char *name;               /* for the log */
	uint8_t mask;                   /* the peripheral's interrupt bits that are the driver's */
	uint8_t rising, falling;        /* of those: which edges */
	void *event;                    /* what the waiting thread sleeps on: the same for all it waits for together */
	/* pmic_irq.c's own */
	vm_offset_t chan;               /* this system's write channel of the peripheral */
	volatile uint32_t armed, came;
	uint64_t count;
};

/* NULL when the peripheral's bits raise the line from here on, or why not (nothing is enabled then) */
const char *hakios_pmic_irq_on(struct hakios_pmic_irq *irq, const struct hakios_spmi *arb, uint32_t channel);
void hakios_pmic_irq_off(struct hakios_pmic_irq *irq);
/* asleep until one of them came or `ms' have passed (0: only looks). True: one came, and its latch is cleared: read what it is of next */
bool hakios_pmic_irq_wait(struct hakios_pmic_irq *const *irqs, unsigned n, uint32_t ms);

#endif /* HAKIOS_PMIC_IRQ_H */
