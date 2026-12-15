/* Part of the loader (included by loader.c, not compiled alone): this unit's identity, from one seed. */
/*
 * This unit's identity: what the factory gives each phone and iBoot reads out of it -- the serial number,
 * the logic board's serial number, the chip's unique ID (ECID), the Wi-Fi and Bluetooth addresses, the
 * hash of the boot manifest. MobileGestalt builds the device's identifier (UDID) from them, and waits for
 * ever where one is missing.
 *
 * All of them come from one 64-bit seed, so that a phone keeps its identity from one boot to the next when
 * it is given the same seed (boot argument identity=<16 hex digits>; tools/identity.py makes one and keeps
 * it), and two phones given different seeds never share one. Without identity= the loader makes a seed itself
 * from a number only this phone has (the SoC's serial number in SMEM's socinfo, mixed with a fixed salt: never
 * the raw number), so the phone is the same device at every boot with nothing on the boot line; identity=random
 * asks for a random seed (another device at every boot), and when the phone has no such number the loader falls
 * back to that.
 *
 * Each value has the form a real one has:
 *   serial number   10 characters, digits and capital letters without I and O (the randomised serial
 *                   numbers Apple has given its devices since 2021)
 *   MLB serial      17 characters of the same alphabet
 *   ECID            a 52-bit number, never 0
 *   addresses       6 bytes, unicast and locally administered (bit 1 of the first byte set, bit 0 clear):
 *                   no maker's prefix is claimed
 *   manifest hash   48 bytes, the length of a SHA-384
 */
#define UNIT_SERIAL_LENGTH      10
#define UNIT_MLB_LENGTH         17

struct unit_identity {
	uint64_t seed;
	char serial[UNIT_SERIAL_LENGTH + 1];
	char mlb[UNIT_MLB_LENGTH + 1];
	uint64_t ecid;
	uint8_t wifi_address[6], bluetooth_address[6];
	uint8_t manifest_hash[48];
};

/* SplitMix64: a 64-bit seed spread over as many well-mixed 64-bit values as are drawn */
static uint64_t
unit_next(uint64_t *state)
{
	uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static void
unit_characters(uint64_t *state, char *out, unsigned count)
{
	static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";       /* 34: no I, no O */

	for (unsigned i = 0; i < count; i++) {
		out[i] = alphabet[unit_next(state) % (sizeof(alphabet) - 1)];
	}
	out[count] = '\0';
}

static void
unit_address(uint64_t *state, uint8_t address[6])
{
	uint64_t r = unit_next(state);

	for (unsigned i = 0; i < 6; i++) {
		address[i] = (uint8_t)(r >> (8 * i));
	}
	address[0] = (uint8_t)((address[0] & ~3u) | 2u);       /* unicast, locally administered */
}

static void
unit_from_seed(uint64_t seed, struct unit_identity *id)
{
	uint64_t state = seed;

	memset(id, 0, sizeof(*id));
	id->seed = seed;
	unit_characters(&state, id->serial, UNIT_SERIAL_LENGTH);
	unit_characters(&state, id->mlb, UNIT_MLB_LENGTH);
	id->ecid = (unit_next(&state) & 0x000fffffffffffffULL) | 0x0001000000000000ULL;
	unit_address(&state, id->wifi_address);
	unit_address(&state, id->bluetooth_address);
	if (id->bluetooth_address[5] == id->wifi_address[5]) {
		id->bluetooth_address[5] ^= 1;          /* (never the Wi-Fi's) */
	}
	for (unsigned i = 0; i < sizeof(id->manifest_hash); i += 8) {
		uint64_t r = unit_next(&state);

		for (unsigned j = 0; j < 8; j++) {
			id->manifest_hash[i + j] = (uint8_t)(r >> (8 * j));
		}
	}
}

/* identity=<16 hex digits> among the boot arguments: the seed it gives, 1; none or not 16 hex digits, 0 */
static int
unit_seed_from_args(const char *args, uint64_t *seed)
{
	static const char key[] = "identity=";

	for (const char *c = args; *c; c++) {
		uint64_t value = 0;
		unsigned digits = 0, k = 0;

		while (key[k] != '\0' && c[k] == key[k]) {
			k++;
		}
		if ((c != args && c[-1] != ' ') || key[k] != '\0') {
			continue;
		}
		for (c += sizeof(key) - 1; *c && *c != ' '; c++, digits++) {
			unsigned d = *c >= '0' && *c <= '9' ? (unsigned)(*c - '0') : *c >= 'a' && *c <= 'f' ? (unsigned)(*c - 'a' + 10) :
			    *c >= 'A' && *c <= 'F' ? (unsigned)(*c - 'A' + 10) : 16u;

			if (d == 16) {
				return 0;
			}
			value = value << 4 | d;
		}
		if (digits != 16) {
			return 0;
		}
		*seed = value;
		return 1;
	}
	return 0;
}

/* the word at C begins with PREFIX */
static int
unit_word_begins(const char *c, const char *prefix)
{
	while (*prefix != 0 && *c == *prefix) {
		c++;
		prefix++;
	}
	return *prefix == 0;
}

/* identity=random among the boot arguments (a word of its own): 1 */
static int
unit_random_requested(const char *args)
{
	for (const char *c = args; *c; c++) {
		if ((c == args || c[-1] == ' ') && unit_word_begins(c, "identity=random") && (c[15] == 0 || c[15] == ' ')) {
			return 1;
		}
	}
	return 0;
}

/* a word identity=... among the boot arguments, whatever follows the =: 1 */
static int
unit_argument_given(const char *args)
{
	for (const char *c = args; *c; c++) {
		if ((c == args || c[-1] == ' ') && unit_word_begins(c, "identity=")) {
			return 1;
		}
	}
	return 0;
}

/* C is the start of a word of the boot arguments that begins identity= (START: the arguments' first character) */
static int
unit_is_identity_argument(const char *c, const char *start)
{
	return (c == start || c[-1] == ' ') && unit_word_begins(c, "identity=");
}

/*
 * ARGS copied to OUT[N...] without its words identity=... (the loader's own), as far as MAX characters of OUT: the new N, and
 * in REST where the copy stopped (its end: all copied). A word identity= past the last that fits is passed over all the same,
 * so a line that fits without it is never cut.
 */
static unsigned
unit_line_without_identity(const char *args, char *out, unsigned n, unsigned max, const char **rest)
{
	const char *c = args;

	while (*c) {
		if (unit_is_identity_argument(c, args)) {
			while (*c && *c != ' ') {
				c++;
			}
			while (*c == ' ') {
				c++;
			}
			continue;
		}
		if (n >= max) {
			break;
		}
		out[n++] = *c++;
	}
	*rest = c;
	return n;
}

/*
 * A stable seed from this phone's hardware. SMEM (the memory the SoC's processors share, laid out by the boot loader as
 * Linux drivers/soc/qcom/smem.c reads it; drivers/board/smem.h) holds item 137, socinfo, whose field serial_num (from
 * version 0.10 of the structure: Linux include/linux/soc/qcom/socinfo.h) is the SoC's own serial number, the same at
 * every boot. Read only: AREA is the memory (SIZE bytes, each read one byte: other processors write there, and device
 * memory takes no wider unaligned read), and everything is checked to lie inside it. 1 and the serial (and the
 * structure's version in FMT), or 0.
 */
#define UNIT_SMEM_TABLE         0x1000u
#define UNIT_SMEM_GLOBAL        0xfffeu
#define UNIT_SMEM_PARTITION     32u             /* a partition's header (smem.h's struct smem_partition): its first entry follows */
#define UNIT_SMEM_SOCINFO       137u
#define UNIT_SOCINFO_SERIAL_AT  96u             /* fmt, id, ver, build_id[32], 12 words of versions 2..8, foundry_id (9); then serial_num (10) */
#define UNIT_SOCINFO_SERIAL_FMT 10u             /* the first version of the structure with serial_num */

static uint32_t
unit_smem_u32(const volatile uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t
unit_smem_u16(const volatile uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static int
unit_smem_socinfo_serial(const volatile uint8_t *area, uint32_t size, uint32_t *serial, uint32_t *fmt)
{
	const volatile uint8_t *t, *part = 0;
	uint32_t table_at, count, offset = 0, psize = 0, cacheline = 0, free_uncached, free_cached, at, found = 0, found_size = 0;

	if (area == 0 || size < UNIT_SMEM_TABLE + 64) {
		return 0;
	}
	table_at = size - UNIT_SMEM_TABLE;
	t = area + table_at;
	count = unit_smem_u32(t + 8);
	if (t[0] != '$' || t[1] != 'T' || t[2] != 'O' || t[3] != 'C' || unit_smem_u32(t + 4) != 1 || count > 64 ||
	    32 + count * 48 > UNIT_SMEM_TABLE) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		const volatile uint8_t *e = t + 32 + i * 48;

		/* (an entry with nothing in it is passed over, as smem.h does) */
		if (unit_smem_u16(e + 12) == UNIT_SMEM_GLOBAL && unit_smem_u16(e + 14) == UNIT_SMEM_GLOBAL && unit_smem_u32(e) != 0 &&
		    unit_smem_u32(e + 4) != 0) {
			offset = unit_smem_u32(e);
			psize = unit_smem_u32(e + 4);
			cacheline = unit_smem_u32(e + 16);
			break;
		}
	}
	if (offset == 0 || psize < UNIT_SMEM_PARTITION || offset > table_at || psize > table_at - offset) {
		return 0;
	}
	part = area + offset;
	if (part[0] != '$' || part[1] != 'P' || part[2] != 'R' || part[3] != 'T' || unit_smem_u32(part + 8) != psize) {
		return 0;
	}
	free_uncached = unit_smem_u32(part + 12);
	free_cached = unit_smem_u32(part + 16);
	if (free_uncached > psize || free_cached > psize) {
		return 0;
	}
	/* from the bottom: an entry (canary, item, size, padding of data, padding of header, 16 bytes), then its item */
	for (at = UNIT_SMEM_PARTITION; at + 16 <= free_uncached;) {
		const volatile uint8_t *e = part + at;
		uint32_t esize = unit_smem_u32(e + 4), pdata = unit_smem_u16(e + 8), phead = unit_smem_u16(e + 10);

		if (unit_smem_u16(e) != 0xa5a5 || esize > psize || pdata > esize || (uint64_t)at + 16 + phead + esize > free_uncached) {
			break;
		}
		if (unit_smem_u16(e + 2) == UNIT_SMEM_SOCINFO) {
			found = offset + at + 16 + phead;
			found_size = esize - pdata;
			break;
		}
		at += 16 + phead + esize;
	}
	/* from the top: an entry with its item in front of it, aligned to the partition's cache line */
	if (found == 0 && cacheline != 0 && (cacheline & (cacheline - 1)) == 0) {
		uint32_t step_back = (16 + cacheline - 1) & ~(cacheline - 1);

		for (at = psize - step_back; psize >= step_back && at > free_cached && at < psize;) {
			const volatile uint8_t *e = part + at;
			uint32_t esize = unit_smem_u32(e + 4), pdata = unit_smem_u16(e + 8);

			if (unit_smem_u16(e) != 0xa5a5 || esize > at || pdata > esize || at - esize < free_cached) {
				break;
			}
			if (unit_smem_u16(e + 2) == UNIT_SMEM_SOCINFO) {
				found = offset + at - esize;
				found_size = esize - pdata;
				break;
			}
			if (esize + step_back > at) {
				break;
			}
			at -= esize + step_back;
		}
	}
	if (found == 0 || found_size < UNIT_SOCINFO_SERIAL_AT + 4 || found > size || found_size > size - found) {
		return 0;
	}
	*fmt = unit_smem_u32(area + found);
	if ((*fmt >> 16) != 0 || (*fmt & 0xffff) < UNIT_SOCINFO_SERIAL_FMT) {
		return 0;               /* (no serial_num in this version, or a major version not known: that word is something else) */
	}
	*serial = unit_smem_u32(area + found + UNIT_SOCINFO_SERIAL_AT);
	return *serial != 0 && *serial != 0xffffffffu;
}

/* The seed of a SoC serial number: a hash with a fixed salt (FNV-1a, then SplitMix64's mixing), so the seed is not the number. */
static uint64_t
unit_seed_from_serial(uint32_t serial)
{
	static const char salt[] = "hakios/unit-identity/v1/socinfo-serial";
	uint64_t h = 0xcbf29ce484222325ULL;

	for (unsigned i = 0; i < sizeof(salt); i++) {
		h = (h ^ (uint8_t)salt[i]) * 0x100000001b3ULL;
	}
	for (unsigned i = 0; i < 4; i++) {
		h = (h ^ (uint8_t)(serial >> (8 * i))) * 0x100000001b3ULL;
	}
	return unit_next(&h);
}
