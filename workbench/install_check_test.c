/*
 * What hakios-install refuses before installd takes an application (components/files/macho_check.h), run as a host program:
 * each scenario writes one Mach-O file of its own shape and asks macho_check() about it.
 *
 *   install_check_test SCENARIO      one scenario (no argument: the names)
 *
 * The files are built here from the formats' own fields: a thin arm64 file, a fat file with the arm64 slice at an offset,
 * LC_ENCRYPTION_INFO_64 with a cryptid, LC_CODE_SIGNATURE with a superblob and a CodeDirectory that names a team or not.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../components/files/macho_check.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define SLICE_AT 0x4000

static void
put_le32(unsigned char *p, uint32_t v)
{
	p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = v >> 24;
}

static void
put_be32(unsigned char *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = (v >> 16) & 0xff; p[2] = (v >> 8) & 0xff; p[3] = v & 0xff;
}

/* a thin arm64 file of SIZE bytes; with CRYPTID (LC_ENCRYPTION_INFO_64), SIGNED (a superblob), TEAM (its CodeDirectory names one) */
static size_t
thin(unsigned char *b, uint32_t cryptid, int with_crypt, int signed_, int team)
{
	size_t n = 32;
	uint32_t ncmds = 0;

	memset(b, 0, 512);
	put_le32(b, 0xfeedfacfu);
	put_le32(b + 4, 0x0100000cu);
	put_le32(b + 8, 0);
	put_le32(b + 12, 2);
	if (with_crypt) {
		put_le32(b + n, 0x2cu); put_le32(b + n + 4, 24); put_le32(b + n + 8, 0); put_le32(b + n + 12, 0);
		put_le32(b + n + 16, cryptid);
		n += 24;
		ncmds++;
	}
	if (signed_) {
		put_le32(b + n, 0x1du); put_le32(b + n + 4, 16); put_le32(b + n + 8, 256); put_le32(b + n + 12, 128);
		n += 16;
		ncmds++;
		/* the superblob at 256: one index entry, the CodeDirectory at 20 */
		put_be32(b + 256, 0xfade0cc0u); put_be32(b + 260, 64); put_be32(b + 264, 1);
		put_be32(b + 268, 0); put_be32(b + 272, 20);
		put_be32(b + 276, 0xfade0c02u); put_be32(b + 280, 52);
		put_be32(b + 284, team ? 0x20200u : 0x20100u);
		put_be32(b + 276 + 48, team ? 56u - 20u : 0u);   /* teamOffset, from the CodeDirectory */
		if (team) {
			memcpy(b + 256 + 56, "ABCDE12345", 11);
		}
	}
	put_le32(b + 16, ncmds);
	put_le32(b + 20, (uint32_t)(n - 32));
	return 512;
}

static int
write_file(const char *path, const unsigned char *b, size_t n)
{
	FILE *f = fopen(path, "wb");
	int ok;

	if (f == NULL) {
		return 0;
	}
	ok = fwrite(b, 1, n, f) == n;
	return fclose(f) == 0 && ok;
}

/* a fat file: the arm64 slice at SLICE_AT, and an x86_64 slice before it when X86 */
static void
fat(unsigned char *out, size_t *n, const unsigned char *slice, size_t slice_n, int x86_only)
{
	memset(out, 0, SLICE_AT + slice_n);
	put_be32(out, 0xcafebabeu);
	put_be32(out + 4, 1);
	put_be32(out + 8, x86_only ? 0x01000007u : 0x0100000cu);
	put_be32(out + 12, 0);
	put_be32(out + 16, SLICE_AT);
	put_be32(out + 20, (uint32_t)slice_n);
	put_be32(out + 24, 14);
	memcpy(out + SLICE_AT, slice, slice_n);
	*n = SLICE_AT + slice_n;
}

static const char *
path_of(const char *name)
{
	static char path[512];
	const char *dir = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";

	snprintf(path, sizeof(path), "%s/hakios_install_check_%s.bin", dir, name);
	return path;
}

static void
expect(const char *name, enum macho_verdict want, uint32_t want_cryptid)
{
	uint32_t cryptid = 99;
	enum macho_verdict got = macho_check(path_of(name), &cryptid);

	CHECK(got == want, "%s: verdict %d, want %d", name, (int)got, (int)want);
	CHECK(cryptid == want_cryptid, "%s: cryptid %u, want %u", name, cryptid, want_cryptid);
}

static void
clean(void)
{
	unsigned char b[512];

	CHECK(write_file(path_of("clean"), b, thin(b, 0, 1, 1, 1)), "write");
	expect("clean", MACHO_OK, 0);
}

static void
encrypted(void)
{
	unsigned char b[512];

	CHECK(write_file(path_of("encrypted"), b, thin(b, 1, 1, 1, 1)), "write");
	expect("encrypted", MACHO_ENCRYPTED, 1);
}

static void
encrypted_without_team(void)
{
	unsigned char b[512];

	/* the encryption is the first thing said: an App Store app is refused for it, whatever its signature */
	CHECK(write_file(path_of("encrypted_no_team"), b, thin(b, 1, 1, 1, 0)), "write");
	expect("encrypted_no_team", MACHO_ENCRYPTED, 1);
}

static void
no_team(void)
{
	unsigned char b[512];

	CHECK(write_file(path_of("no_team"), b, thin(b, 0, 1, 1, 0)), "write");
	expect("no_team", MACHO_NO_TEAM, 0);
}

static void
unsigned_file(void)
{
	unsigned char b[512];

	CHECK(write_file(path_of("unsigned"), b, thin(b, 0, 0, 0, 0)), "write");
	expect("unsigned", MACHO_NO_TEAM, 0);
}

static void
fat_clean_and_encrypted(void)
{
	unsigned char slice[512], out[SLICE_AT + 512];
	size_t n;

	thin(slice, 0, 1, 1, 1);
	fat(out, &n, slice, 512, 0);
	CHECK(write_file(path_of("fat_clean"), out, n), "write");
	expect("fat_clean", MACHO_OK, 0);
	thin(slice, 1, 1, 1, 1);
	fat(out, &n, slice, 512, 0);
	CHECK(write_file(path_of("fat_encrypted"), out, n), "write");
	expect("fat_encrypted", MACHO_ENCRYPTED, 1);
}

static void
not_arm64(void)
{
	unsigned char slice[512], out[SLICE_AT + 512];
	size_t n;

	thin(slice, 0, 1, 1, 1);
	fat(out, &n, slice, 512, 1);
	CHECK(write_file(path_of("no_arm64"), out, n), "write");
	expect("no_arm64", MACHO_NOT_MACHO, 0);
	CHECK(write_file(path_of("text"), (const unsigned char *)"#!/bin/sh\necho hi\n", strlen("#!/bin/sh\necho hi\n")), "write");
	expect("text", MACHO_NOT_MACHO, 0);
	expect("missing_file_does_not_exist", MACHO_NOT_MACHO, 0);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "clean", clean }, { "encrypted", encrypted }, { "encrypted_without_team", encrypted_without_team },
		{ "no_team", no_team }, { "unsigned", unsigned_file }, { "fat", fat_clean_and_encrypted },
		{ "not_arm64", not_arm64 },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
