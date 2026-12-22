/*
 * The boot arguments built into a kernel (Linux's CONFIG_CMDLINE): the loader's line first, then each built-in
 * argument whose name the loader's line does not have. The loader's line holds 607 characters and most of a board's
 * arguments never change, so they are the kernel's (KERNEL_DEFCONFIG, tools/gen_headers.py) and a run's line has only
 * what the loader itself reads and what the run changes.
 */
#ifndef HAKIOS_CMDLINE_H
#define HAKIOS_CMDLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* user space reads kern.bootargs into 1024 bytes, some of it with one byte less */
#define HAKIOS_BOOT_LINE_MAX    1023

/* the length of ARG's name: up to the '=', or the second one (caenv=KEY=VALUE is one of several caenv=, one for each KEY,
 * as ./bench has it) */
static inline size_t
hakios_cmdline_key(const char *arg, size_t length)
{
	size_t key = length;
	unsigned equals = 0;

	for (size_t i = 0; i < length && equals < 2; i++) {
		if (arg[i] == '=') {
			key = i;
			equals++;
		}
	}
	return key;
}

/* the next word of *AT, *AT moved past it: its length, 0 at the end */
static inline size_t
hakios_cmdline_word(const char **at, const char **word)
{
	while (**at == ' ') {
		(*at)++;
	}
	*word = *at;
	while (**at != '\0' && **at != ' ') {
		(*at)++;
	}
	return (size_t)(*at - *word);
}

static inline bool
hakios_cmdline_has(const char *line, const char *key, size_t length)
{
	const char *word;
	size_t n;

	while ((n = hakios_cmdline_word(&line, &word)) != 0) {
		if (hakios_cmdline_key(word, n) == length && memcmp(word, key, length) == 0) {
			return true;
		}
	}
	return false;
}

/* GIVEN and what of BUILTIN it does not name, into OUT (SIZE bytes, more than GIVEN has): how many had no room. An
 * overridden argument is left out, not only put later: some readers look for "NAME=1" anywhere in the line.
 * cmdline_builtin=0 in GIVEN: GIVEN alone. */
static inline unsigned
hakios_cmdline_merge(const char *given, const char *builtin, char *out, size_t size)
{
	size_t used = strlen(given), n;
	unsigned dropped = 0;
	const char *word, *off = given;

	memcpy(out, given, used + 1);
	while ((n = hakios_cmdline_word(&off, &word)) != 0) {
		if (n == sizeof("cmdline_builtin=0") - 1 && memcmp(word, "cmdline_builtin=0", n) == 0) {
			return 0;
		}
	}
	while ((n = hakios_cmdline_word(&builtin, &word)) != 0) {
		if (hakios_cmdline_has(given, word, hakios_cmdline_key(word, n))) {
			continue;
		}
		if (used + 1 + n + 1 > size) {
			dropped++;
			continue;
		}
		out[used++] = ' ';
		memcpy(out + used, word, n);
		used += n;
		out[used] = '\0';
	}
	return dropped;
}

#endif /* HAKIOS_CMDLINE_H */
