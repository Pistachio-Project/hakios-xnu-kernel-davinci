/* components/video/annexb.h: NAL units out of an Annex B stream, short and long start codes, trailing zeros, empty units, cut ends */
#include <stdio.h>
#include <string.h>
#include "../components/video/annexb.h"

#define CHECK(v) do { if (!(v)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); return 1; } } while (0)

int
main(void)
{
	static const uint8_t s[] = { 0, 0, 0, 1, 0x67, 0x42, 0, 1, 9, 0, 0, 1, 0x68, 0xce, 0, 0, 0, 0, 1, 0, 0, 1, 0x65, 0, 0, 3, 1, 0x80, 0, 0 };
	size_t at = 0, len = 0;
	const uint8_t *n;

	n = annexb_next(s, sizeof(s), &at, &len);
	CHECK(n == s + 4 && len == 5 && nal_kind(n, false) == NAL_PARAMS);
	n = annexb_next(s, sizeof(s), &at, &len);
	CHECK(n == s + 12 && len == 2 && nal_kind(n, false) == NAL_PARAMS);
	n = annexb_next(s, sizeof(s), &at, &len);       /* (an empty unit before it) */
	CHECK(n == s + 22 && len == 6 && nal_kind(n, false) == NAL_KEY);
	CHECK(annexb_next(s, sizeof(s), &at, &len) == NULL && at == sizeof(s));
	CHECK(annexb_next(s, sizeof(s), &at, &len) == NULL);
	for (size_t cut = 0; cut <= sizeof(s); cut++) { /* (never past the end, always done) */
		uint8_t copy[sizeof(s)];
		int units = 0;

		memcpy(copy, s, cut);
		for (at = 0; (n = annexb_next(copy, cut, &at, &len)) != NULL; units++) {
			CHECK(n >= copy && n + len <= copy + cut && len > 0);
		}
		CHECK(units <= 3);
	}
	{
		static const uint8_t vps = 32 << 1, idr = 19 << 1, trail = 1 << 1, aud = 35 << 1;

		CHECK(nal_kind(&vps, true) == NAL_PARAMS && nal_kind(&idr, true) == NAL_KEY && nal_kind(&trail, true) == NAL_SLICE &&
		    nal_kind(&aud, true) == NAL_DROP);
	}
	puts("annexb: ok");
	return 0;
}
