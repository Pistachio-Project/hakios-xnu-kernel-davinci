/* The boot arguments built into a kernel, merged with the loader's line (drivers/board/cmdline.h). */
#include <assert.h>
#include <stdio.h>
#include "../drivers/board/cmdline.h"

static void
is(const char *given, const char *builtin, size_t size, const char *wanted, unsigned dropped)
{
	char out[128];
	unsigned n = hakios_cmdline_merge(given, builtin, out, size);

	if (strcmp(out, wanted) != 0 || n != dropped) {
		printf("FAIL: \"%s\" + \"%s\": \"%s\" (%u dropped)\n", given, builtin, out, n);
		assert(0);
	}
}

int
main(void)
{
	is("a=1", "b=2 c", 128, "a=1 b=2 c", 0);
	is("gpu=0 ", " gpu=1  metal=1", 128, "gpu=0  metal=1", 0);        /* the run's wins, and gpu=1 is nowhere */
	is("gpu_log=1", "gpu=1", 128, "gpu_log=1 gpu=1", 0);              /* a longer name is another */
	is("xgpu=1", "gpu=1", 128, "xgpu=1 gpu=1", 0);
	is("-v", "-v x", 128, "-v x", 0);
	is("caenv=A=0", "caenv=A=1 caenv=B=1", 128, "caenv=A=0 caenv=B=1", 0);
	is("", "a=1", 128, " a=1", 0);
	is("a=1 cmdline_builtin=0", "b=1", 128, "a=1 cmdline_builtin=0", 0);
	is("a=1", "long=argument b=2", 8, "a=1 b=2", 1);                  /* exactly full; what does not fit is counted */
	is("a=1", "b=2", 7, "a=1", 1);
	puts("cmdline_test ok");
	return 0;
}
