/*
 * The boot arguments the kernel and user space read (PE_boot_args(), kern.bootargs): the loader's line and those built
 * into this kernel (cmdline.h).
 *
 * Boot-arg cmdline_builtin=0: the loader's line alone, as BENCH_PLAIN=1 asks.
 */
#include "cmdline.h"
#include "cmdline_builtin.h"            /* (HAKIOS_CMDLINE, "" without a KERNEL_DEFCONFIG: tools/gen_headers.py) */
#include "log.h"

static char line[HAKIOS_BOOT_LINE_MAX];
static unsigned dropped;
static bool made;

/* first called by the one processor there is at the start, before anything else reads an argument */
char *
hakios_boot_line(char *given)
{
	if (sizeof(HAKIOS_CMDLINE) == 1) {
		return given;
	}
	if (!made) {
		dropped = hakios_cmdline_merge(given, HAKIOS_CMDLINE, line, sizeof(line));
		made = true;
	}
	return line;
}

void
hakios_cmdline_report(void)
{
	if (sizeof(HAKIOS_CMDLINE) == 1) {
		return;
	}
	hakios_say("cmdline: with this kernel's own arguments (%s): %s\n", HAKIOS_CMDLINE_MADE_OF, line);
	if (dropped != 0) {
		hakios_say("cmdline: %u of this kernel's own arguments had no room in the line and are NOT SET\n", dropped);
	}
}
