/*
 * macho_check.h: what components/files/install.m needs to know of an application's main executable before installd
 * takes it, read from the file (the header and the load commands, and the code signature's index and CodeDirectory:
 * nothing else of the file is read, though the file may be a large one).
 *
 *   MACHO_ENCRYPTED   LC_ENCRYPTION_INFO(_64) of its arm64 slice has cryptid != 0. An App Store app's code is
 *                     encrypted by FairPlay; it does not run without the keys a device holds, so it is refused here.
 *   MACHO_NO_TEAM     its code signature names no team identifier (CodeDirectory version >= 0x20200 with teamOffset).
 *                     The kernel takes an ad hoc binary with no team for a platform binary (kernel/overlay/bsd/kern/
 *                     kern_minimac.c), which would give an installed app Apple's own privileges.
 *   MACHO_NOT_MACHO   not a file with an arm64 slice, or unreadable.
 *   MACHO_OK          neither of those.
 *
 * Constants are the Mach-O and code-signing ones (mach-o/loader.h, kern/cs_blobs.h), written out so that the host
 * test (workbench/install_check_test.c) compiles this file too. The file is little-endian for the Mach-O headers and
 * big-endian for fat headers and the code signature, as the formats are. Parsed by tools/ipa.py as well.
 */
#ifndef HAKIOS_MACHO_CHECK_H
#define HAKIOS_MACHO_CHECK_H

#include <stdint.h>
#include <stdio.h>

enum macho_verdict { MACHO_OK = 0, MACHO_ENCRYPTED, MACHO_NO_TEAM, MACHO_NOT_MACHO };

#define MACHO_CPU_ARM64         0x0100000cu
#define MACHO_MAGIC_64          0xfeedfacfu
#define MACHO_FAT_MAGIC         0xcafebabeu
#define MACHO_LC_ENCRYPTION_32  0x21u
#define MACHO_LC_ENCRYPTION_64  0x2cu
#define MACHO_LC_CODE_SIGNATURE 0x1du
#define MACHO_CS_SUPERBLOB      0xfade0cc0u
#define MACHO_CS_CODEDIRECTORY  0xfade0c02u
#define MACHO_CS_SLOT_CODEDIR   0u
#define MACHO_CS_SUPPORTSTEAMID 0x20200u

static inline uint32_t
macho_le32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint32_t
macho_be32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static inline int
macho_read(FILE *f, long at, void *buf, size_t n)
{
	return fseek(f, at, SEEK_SET) == 0 && fread(buf, 1, n, f) == n;
}

/* the offset of the arm64 slice (0 for a thin file), or -1 */
static inline long
macho_slice(FILE *f)
{
	unsigned char h[8], a[20];

	if (!macho_read(f, 0, h, sizeof(h))) {
		return -1;
	}
	if (macho_be32(h) == MACHO_FAT_MAGIC) {
		uint32_t n = macho_be32(h + 4);

		for (uint32_t i = 0; i < n && i < 16; i++) {
			if (!macho_read(f, 8 + 20L * i, a, sizeof(a))) {
				return -1;
			}
			if (macho_be32(a) == MACHO_CPU_ARM64) {
				return (long)macho_be32(a + 8);
			}
		}
		return -1;
	}
	return macho_le32(h) == MACHO_MAGIC_64 && macho_le32(h + 4) == MACHO_CPU_ARM64 ? 0 : -1;
}

/* whether the code signature at CS (its superblob) has a CodeDirectory that names a team */
static inline int
macho_has_team(FILE *f, long cs)
{
	unsigned char b[52];
	uint32_t count, team_at;

	if (cs < 0 || !macho_read(f, cs, b, 12) || macho_be32(b) != MACHO_CS_SUPERBLOB) {
		return 0;
	}
	count = macho_be32(b + 8);
	for (uint32_t i = 0; i < count && i < 8; i++) {
		if (!macho_read(f, cs + 12 + 8L * i, b, 8)) {
			return 0;
		}
		if (macho_be32(b) != MACHO_CS_SLOT_CODEDIR) {
			continue;
		}
		if (!macho_read(f, cs + macho_be32(b + 4), b, sizeof(b)) || macho_be32(b) != MACHO_CS_CODEDIRECTORY ||
		    macho_be32(b + 8) < MACHO_CS_SUPPORTSTEAMID) {
			return 0;
		}
		team_at = macho_be32(b + 48);
		return team_at != 0;
	}
	return 0;
}

/* the verdict for the file at PATH; *CRYPTID is set to the cryptid found (0 when there is no such command) */
static inline enum macho_verdict
macho_check(const char *path, uint32_t *cryptid)
{
	FILE *f = fopen(path, "rb");
	unsigned char hdr[32], lc[20];
	long base, at, cs = -1;
	uint32_t ncmds;
	enum macho_verdict verdict = MACHO_OK;

	*cryptid = 0;
	if (f == NULL) {
		return MACHO_NOT_MACHO;
	}
	base = macho_slice(f);
	if (base < 0 || !macho_read(f, base, hdr, sizeof(hdr))) {
		fclose(f);
		return MACHO_NOT_MACHO;
	}
	ncmds = macho_le32(hdr + 16);
	at = base + 32;
	for (uint32_t i = 0; i < ncmds; i++) {
		uint32_t cmd, size;

		if (!macho_read(f, at, lc, 8)) {
			verdict = MACHO_NOT_MACHO;
			break;
		}
		cmd = macho_le32(lc);
		size = macho_le32(lc + 4);
		if (size < 8) {
			verdict = MACHO_NOT_MACHO;
			break;
		}
		if ((cmd == MACHO_LC_ENCRYPTION_32 || cmd == MACHO_LC_ENCRYPTION_64) && macho_read(f, at, lc, 20)) {
			*cryptid = macho_le32(lc + 16);
		} else if (cmd == MACHO_LC_CODE_SIGNATURE && macho_read(f, at, lc, 16)) {
			cs = base + (long)macho_le32(lc + 8);
		}
		at += size;
	}
	if (verdict == MACHO_OK && *cryptid != 0) {
		verdict = MACHO_ENCRYPTED;
	} else if (verdict == MACHO_OK && !macho_has_team(f, cs)) {
		verdict = MACHO_NO_TEAM;
	}
	fclose(f);
	return verdict;
}

#endif /* HAKIOS_MACHO_CHECK_H */
