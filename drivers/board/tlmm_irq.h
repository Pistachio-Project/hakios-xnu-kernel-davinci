/*
 * The pin controller's summary interrupt: one line for every pin of the SoC (the tlmm node's `interrupts = <0 208 0>'
 * in Android's sdmmagpie DT), shared here by the drivers that wait for a pin. A client looks at its own pin's status
 * and says whether the summary was for it; if nobody says so, or a client wants it, the line stays masked until a
 * client unmasks it before it sleeps (gic_v3_spi_unmask()). A client that has cleared its pin itself needs no mask.
 * Weak definitions: the drivers that include this share one table and one handler, without a file of their own.
 */
#ifndef HAKIOS_TLMM_IRQ_H
#define HAKIOS_TLMM_IRQ_H

#include <mach/mach_types.h>
#include <stdbool.h>

#define TLMM_SUMMARY_SPI        208
#define TLMM_SUMMARY_INTID      (TLMM_SUMMARY_SPI + 32)
#define TLMM_IRQ_CLIENTS        2       /* touch (gt9889.c) and NFC (nfc.c) */

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

typedef bool (*hakios_tlmm_irq_fn)(void);       /* in interrupt context: true if the summary was for this client's pin */

__attribute__((weak)) hakios_tlmm_irq_fn hakios_tlmm_irq_client[TLMM_IRQ_CLIENTS];

__attribute__((weak)) void
hakios_tlmm_irq_dispatch(void *context, uint32_t intid)
{
	bool mine = false;

	(void)context;
	for (unsigned i = 0; i < TLMM_IRQ_CLIENTS; i++) {
		hakios_tlmm_irq_fn fn = __atomic_load_n(&hakios_tlmm_irq_client[i], __ATOMIC_SEQ_CST);

		mine |= fn != NULL && fn();
	}
	if (!mine) {
		gic_v3_spi_mask(intid);         /* (level: nobody's pin, masked so that it does not come straight back) */
	}
}

/* A client added, and the line taken if no other client has taken it. KERN_SUCCESS or why not. */
static inline kern_return_t
hakios_tlmm_irq_add(hakios_tlmm_irq_fn fn)
{
	for (unsigned i = 0; i < TLMM_IRQ_CLIENTS; i++) {
		hakios_tlmm_irq_fn none = NULL;

		if (__atomic_compare_exchange_n(&hakios_tlmm_irq_client[i], &none, fn, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) || none == fn) {
			kern_return_t kr = gic_v3_spi_attach(TLMM_SUMMARY_INTID, false, hakios_tlmm_irq_dispatch, NULL);

			return kr == KERN_NAME_EXISTS ? KERN_SUCCESS : kr;
		}
	}
	return KERN_RESOURCE_SHORTAGE;
}

#endif /* HAKIOS_TLMM_IRQ_H */
