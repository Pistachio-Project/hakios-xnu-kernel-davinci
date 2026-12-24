/*
 * The merge of a shadow copy back into its surface (HakiosMetalCA.m's -hakiosWriteBackShadow).
 *
 * Plain C, no Objective-C: the plug-in includes it, and the host's tests (tests/shadow_copy_test.cpp) do too.
 */
#ifndef SHADOW_COPY_H
#define SHADOW_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Only the bytes the copy changed from its base go back, so the rows and bytes another writer changed meanwhile survive. */
static inline void
shadow_merge(uint8_t *surface, const uint8_t *now, const uint8_t *base, size_t row, size_t rows)
{
	for (size_t r = 0; r < rows; r++) {
		const size_t off = r * row;

		if (memcmp(now + off, base + off, row) == 0) {
			continue;
		}
		for (size_t i = off; i < off + row; i++) {
			if (now[i] != base[i]) {
				surface[i] = now[i];
			}
		}
	}
}

#endif
