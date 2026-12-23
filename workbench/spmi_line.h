/*
 * The GIC as the PMICs' interrupts have it (board/pmic_irq.c), for tests on spmi_model.h: a thread that calls the driver's handler
 * as long as the arbiter's line is high and not masked, as a level interrupt does.
 */
#ifndef SPMI_LINE_H
#define SPMI_LINE_H

#include <unistd.h>
#include "spmi_model.h"

static void (*line_handler)(void *, uint32_t);
static volatile bool line_masked, line_cut, line_stuck; /* cut: nothing comes through; stuck: high whatever the model says */
static volatile unsigned line_calls;
static pthread_t line_thread;

static void *
line_run(void *unused)
{
	for (;;) {
		if (!line_masked && !line_cut && (line_stuck || spmi_line())) {
			line_calls++;
			line_handler(NULL, 481 + 32);
		} else {
			usleep(50);
		}
	}
	return unused;
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context __unused)
{
	if (intid != 481 + 32 || edge || line_handler != NULL) {
		return KERN_FAILURE;    /* (one owner a line, as the real one) */
	}
	line_handler = handler;
	return pthread_create(&line_thread, NULL, line_run, NULL) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}
void gic_v3_spi_mask(uint32_t intid __unused) { line_masked = true; }
void gic_v3_spi_unmask(uint32_t intid __unused) { line_masked = false; }

#endif /* SPMI_LINE_H */
