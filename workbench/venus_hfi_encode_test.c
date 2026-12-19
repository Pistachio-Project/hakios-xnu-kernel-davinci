#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../drivers/board/venus_hfi_encode.h"

#define CHECK(v) do { if (!(v)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); return 1; } } while (0)

int main(void)
{
	uint32_t p[8] = { 0 };
	venus_enc_session_init(p, 0x76656e75u, 1, 2);
	CHECK(p[0] == 20 && p[1] == 0x10007 && p[2] == 0x76656e75 && p[3] == 1 && p[4] == 2);
	venus_enc_set_property(p, 0x76656e75u, 0x1001, 1, 320, 240, 3);
	CHECK(p[0] == 32 && p[1] == 0x11001 && p[2] == 0x76656e75 && p[3] == 1);
	CHECK(p[4] == 0x1001 && p[5] == 1 && p[6] == 320 && p[7] == 240);
	venus_enc_set_property(p, 0x76656e75u, 0x1006, 512000, 0, 0, 1);
	CHECK(p[0] == 24 && p[4] == 0x1006 && p[5] == 512000);
	puts("venus HFI encoder packet builders: ok");
	return 0;
}
