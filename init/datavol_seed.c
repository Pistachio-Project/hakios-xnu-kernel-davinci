/*
 * datavol_seed: put a ready-made HFS Plus volume onto the data window of the phone's flash, from inside the phone.
 *
 * Why: the data volume (boot-arg var_hfs=ufs_darwin_data, init/init.c mount_data_volume) is HFS Plus, and the kernel
 * can mount one but cannot make one. Nobody wants to have to flash the partition from fastboot to get a first volume,
 * so the volume is made on the host (tools/mkdatavol.py --raw, then fixed up and checked with fsck.hfsplus), packed
 * into a "seed" file that ships in the root image, and this program writes the seed through the kernel's native UFS
 * write path (drivers/board/ufshc.c, gate ufs_native_write=2; node /dev/rufs_darwin_data, whose block 0 is absolute
 * LBA 12158976 = the data window's first block, drivers/board/ufs.c).
 *
 *   datavol_seed [--replace] [--node NODE] [SEEDFILE]
 *
 * It is run by init, once, before the volume is mounted, only with boot-args var_hfs=NODE and var_hfs_format=1 (a
 * volume that is already there is left alone) or var_hfs_format=2 (it is replaced). It writes nothing otherwise.
 *
 * THE SEED FILE (all numbers little endian)
 *
 *   offset  size  what
 *   0       8     magic "HKDVSEED"
 *   8       4     version, 1
 *   12      4     hdr_bytes: size of the header with its extent table, a multiple of 4096 (the payload starts there)
 *   16      4     nextents
 *   20      4     block_size, 4096
 *   24      8     volume_blocks: the size of the volume the seed belongs to, in blocks. It must be EXACTLY the size of
 *                 the node it is written to (3,129,339 on the phone, what tools/mkdatavol.py --raw makes: the data
 *                 window less the 64 MiB scratch area the write tests use): a volume of another size would put its
 *                 alternate volume header (the volume's last block, less 1024 bytes) where the kernel does not look
 *   32      8     payload_blocks: the blocks that follow the header in the file, the sum of the DATA extents
 *   40      8     flags, zero
 *   48      32    sha256 of the file from byte 80 to its end (the extent table, the padding and the payload)
 *   80      ...   the extent table: nextents * { u64 first_block, u64 count_and_kind }, then zeros up to hdr_bytes.
 *                 count_and_kind: the low 63 bits are the number of blocks; bit 63 (SEED_ZERO) set makes it a ZERO
 *                 extent, whose blocks are written as zeros and have nothing in the payload; clear, a DATA extent,
 *                 whose blocks are the next ones of the payload.
 *
 * The extents are in ascending order and do not overlap; each lies inside the volume. Together they are every block
 * the volume's allocation bitmap marks used, plus its last block (the alternate volume header). The used blocks that
 * are all zeros (most of an empty volume: the journal, the B-trees' empty nodes, the bitmap past its first block) are
 * ZERO extents so the seed stays small, but they ARE written: the flash under them holds old data, and an allocation
 * bitmap block left with old bytes in it would mark random blocks used. Blocks that no extent names are free space,
 * which HFS Plus never reads before it writes it, and are not touched. The file's size must be exactly hdr_bytes +
 * payload_blocks * 4096. tools/mkseed.py makes the seed from the volume's raw image (and checks it by expanding it onto
 * a copy whose every byte is 0xA5 and running fsck.hfsplus on that); it is not part of this program.
 *
 * WHAT IT DOES, IN THIS ORDER, AND STOPS AT THE FIRST FAILURE
 *
 *  1. reads and validates the seed (magic, version, sizes, extents, sha256 over the whole file, one full read).
 *  2. opens the node read/write and looks at its block 0: bytes 1024..1025 (the volume header's signature) "H+" or
 *     "HX" mean a volume is there. Without --replace the program says so and exits 3, writing nothing (init then
 *     mounts it: that is what "format once" means). With --replace the signature is first destroyed (block 0 written
 *     as zeros and synchronised), so that a reset in the middle of the copy leaves no volume that looks whole.
 *  3. writes every extent in chunks of at most 1 MiB, block aligned, with pwrite() on the raw node, EXCEPT block 0.
 *  4. DKIOCSYNCHRONIZE (the flash's cache made durable), then block 0 (with the volume header: a volume exists only
 *     once everything else of it is on the flash), then DKIOCSYNCHRONIZE again.
 *  5. reads every written block back (block 0 included) and compares it with the seed; any difference is logged
 *     (the first few, with the block number) and makes the exit status 1.
 *
 * Lines are prefixed "datavol: ". Exit status: 0 the volume was written and read back right; 1 failure (the volume may
 * be partly written and has no signature, so no mount is tried and the next boot may seed again); 3 a volume was
 * already there and was left alone.
 *
 * It only ever writes the node it is given inside the seed's validated range, and the kernel refuses anything outside
 * the data window by itself (ufs_native_write gate); with the gate at 0 every pwrite fails with an error, which is
 * said and is exit 1 without a byte written.
 */
#ifdef DATAVOL_HOST
/* host test build: the same code over files and the host's libc (the node is an ordinary file) */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define DV_SYNC(fd)     fsync(fd)
#else
#include "mini.h"
/* DKIOCSYNCHRONIZE = _IOW('d', 22, dk_synchronize_t[24 bytes]); the kernel's node makes the cache durable and ignores the argument */
#define DKIOCSYNCHRONIZE        0x80186416ul
#define DV_SYNC(fd)     dv_sync_ioctl(fd)
static int
dv_sync_ioctl(int fd)
{
	uint64_t arg[3] = { 0, 0, 0 };          /* offset 0, length 0 = the whole device, options 0 */

	return (int)mini_syscall(SYS_ioctl, fd, (long)DKIOCSYNCHRONIZE, (long)arg, 0, 0, 0) == 0 ? 0 : -1;
}
#endif

#define BLOCK           4096u
#define CHUNK           (1024u * 1024u)
#define CHUNK_BLOCKS    (CHUNK / BLOCK)
#define MAX_VOLUME      3129339ull      /* tools/mkdatavol.py: the data window less the 64 MiB scratch area */
#define FIXED_HDR       80u
#define MAX_EXTENTS     4096u
#define DEFAULT_NODE    "/dev/rufs_darwin_data"
#define MAX_REPORTED    8
#define SEED_ZERO       (1ull << 63)    /* in an extent's count: its blocks are zeros, not in the payload */

#define EXIT_FAIL       1
#define EXIT_EXISTS     3

static const char magic[8] = { 'H', 'K', 'D', 'V', 'S', 'E', 'E', 'D' };

static unsigned char bufa[CHUNK], bufb[CHUNK];
static const unsigned char zeros[CHUNK];       /* what a ZERO extent is written from and compared with */

/* ---- sha256 (FIPS 180-4), the small way ---- */
struct sha {
	uint32_t h[8];
	uint64_t total;
	unsigned char block[64];
	unsigned fill;
};

static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROR(x, n)       (((x) >> (n)) | ((x) << (32 - (n))))

static void
sha_init(struct sha *s)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
		                        0x5be0cd19 };

	memcpy(s->h, iv, sizeof(iv));
	s->total = 0;
	s->fill = 0;
}

static void
sha_block(struct sha *s, const unsigned char *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, h;

	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));

		h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void
sha_add(struct sha *s, const void *data, size_t n)
{
	const unsigned char *p = data;

	s->total += n;
	while (n > 0) {
		size_t take = 64 - s->fill < n ? 64 - s->fill : n;

		memcpy(s->block + s->fill, p, take);
		s->fill += (unsigned)take;
		p += take;
		n -= take;
		if (s->fill == 64) {
			sha_block(s, s->block);
			s->fill = 0;
		}
	}
}

static void
sha_done(struct sha *s, unsigned char out[32])
{
	uint64_t bits = s->total * 8;
	unsigned char pad[72];
	unsigned padlen = (s->fill < 56 ? 56 : 120) - s->fill;

	memset(pad, 0, sizeof(pad));
	pad[0] = 0x80;
	for (int i = 0; i < 8; i++) {
		pad[padlen + i] = (unsigned char)(bits >> (56 - 8 * i));
	}
	sha_add(s, pad, padlen + 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (unsigned char)(s->h[i] >> 24);
		out[4 * i + 1] = (unsigned char)(s->h[i] >> 16);
		out[4 * i + 2] = (unsigned char)(s->h[i] >> 8);
		out[4 * i + 3] = (unsigned char)s->h[i];
	}
}

/* ---- the seed ---- */
struct extent {
	uint64_t first, n;
	uint64_t file_block;            /* where its blocks are in the payload, in blocks (DATA extents) */
	int zero;                       /* a ZERO extent: written as zeros, nothing in the payload */
};

static struct extent ext[MAX_EXTENTS];
static unsigned next;
static uint64_t volume_blocks, payload_blocks;
static uint32_t hdr_bytes;

static uint32_t
rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
rd64(const unsigned char *p)
{
	return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void
say_failure(const char *what, long long a)
{
	printf("datavol: %s %lld\n", what, a);
}

/* read exactly N bytes at OFF; 0 if all of them came */
static int
read_exact(int fd, void *buf, size_t n, uint64_t off)
{
	unsigned char *p = buf;

	while (n > 0) {
		ssize_t got = pread(fd, p, n, (off_t)off);

		if (got <= 0) {
			return -1;
		}
		p += got;
		n -= (size_t)got;
		off += (uint64_t)got;
	}
	return 0;
}

static int
write_exact(int fd, const void *buf, size_t n, uint64_t off)
{
	const unsigned char *p = buf;

	while (n > 0) {
		ssize_t put = pwrite(fd, p, n, (off_t)off);

		if (put <= 0) {
			return -1;
		}
		p += put;
		n -= (size_t)put;
		off += (uint64_t)put;
	}
	return 0;
}

/* Read the header and the extent table, check everything, then hash the rest of the file. 0 if the seed is good. */
static int
load_seed(int fd, uint64_t file_size)
{
	static unsigned char head[CHUNK];
	struct sha sha;
	unsigned char want[32], got[32];
	uint64_t pos, sum = 0, at = 0;

	if (file_size < BLOCK || read_exact(fd, head, BLOCK, 0) != 0) {
		printf("datavol: seed too short or unreadable\n");
		return -1;
	}
	if (memcmp(head, magic, 8) != 0 || rd32(head + 8) != 1) {
		printf("datavol: seed: bad magic or version (want HKDVSEED, 1)\n");
		return -1;
	}
	hdr_bytes = rd32(head + 12);
	next = rd32(head + 16);
	volume_blocks = rd64(head + 24);
	payload_blocks = rd64(head + 32);
	if (rd32(head + 20) != BLOCK || hdr_bytes < BLOCK || hdr_bytes % BLOCK != 0 || hdr_bytes > CHUNK ||
	    next == 0 || next > MAX_EXTENTS || FIXED_HDR + (uint64_t)next * 16 > hdr_bytes) {
		printf("datavol: seed: bad header (block size %u, header %u bytes, %u extents)\n", rd32(head + 20), hdr_bytes, next);
		return -1;
	}
	if (rd64(head + 40) != 0 || volume_blocks == 0 || volume_blocks > MAX_VOLUME || payload_blocks == 0 ||
	    payload_blocks > volume_blocks ||
	    file_size != (uint64_t)hdr_bytes + payload_blocks * BLOCK) {
		printf("datavol: seed: bad sizes (volume %llu blocks, payload %llu blocks, file %llu bytes)\n",
		    (unsigned long long)volume_blocks, (unsigned long long)payload_blocks, (unsigned long long)file_size);
		return -1;
	}
	if (hdr_bytes > BLOCK && read_exact(fd, head + BLOCK, hdr_bytes - BLOCK, BLOCK) != 0) {
		printf("datavol: seed: the extent table is unreadable\n");
		return -1;
	}
	memcpy(want, head + 48, 32);
	for (unsigned i = 0; i < next; i++) {
		ext[i].first = rd64(head + FIXED_HDR + 16 * i);
		ext[i].n = rd64(head + FIXED_HDR + 16 * i + 8);
		ext[i].zero = (ext[i].n & SEED_ZERO) != 0;
		ext[i].n &= ~SEED_ZERO;
		ext[i].file_block = sum;
		if (ext[i].n == 0 || ext[i].first > volume_blocks || ext[i].n > volume_blocks - ext[i].first ||
		    (i > 0 && ext[i].first < ext[i - 1].first + ext[i - 1].n)) {
			printf("datavol: seed: extent %u (%llu + %llu) is outside the volume, empty, or out of order\n", i,
			    (unsigned long long)ext[i].first, (unsigned long long)ext[i].n);
			return -1;
		}
		if (!ext[i].zero) {
			sum += ext[i].n;
		}
	}
	if (sum != payload_blocks) {
		printf("datavol: seed: the extents add up to %llu blocks, the header says %llu\n", (unsigned long long)sum,
		    (unsigned long long)payload_blocks);
		return -1;
	}
	/* sha256 of everything from byte 80: the table (already in head), then the file's rest, a chunk at a time */
	sha_init(&sha);
	sha_add(&sha, head + FIXED_HDR, hdr_bytes - FIXED_HDR);
	for (pos = hdr_bytes; pos < file_size; pos += at) {
		at = file_size - pos < CHUNK ? file_size - pos : CHUNK;
		if (read_exact(fd, bufa, at, pos) != 0) {
			printf("datavol: seed: read error at byte %llu\n", (unsigned long long)pos);
			return -1;
		}
		sha_add(&sha, bufa, at);
	}
	sha_done(&sha, got);
	if (memcmp(want, got, 32) != 0) {
		printf("datavol: seed: sha256 does not match the header: the file is damaged\n");
		return -1;
	}
	return 0;
}

/* The device's block 0 says a volume is there (volume header at byte 1024: "H+" or "HX")? 1 yes, 0 no, -1 unreadable */
static int
volume_present(int dev)
{
	static unsigned char b[BLOCK];

	if (read_exact(dev, b, BLOCK, 0) != 0) {
		return -1;
	}
	return (b[1024] == 'H' && (b[1025] == '+' || b[1025] == 'X'));
}

/* Write BLOCKS blocks of the payload (starting at payload block PB), or zeros (ZERO), to volume block AT. 0 if it all went */
static int
copy_range(int seed, int dev, uint64_t at, uint64_t pb, uint64_t blocks, int zero)
{
	while (blocks > 0) {
		uint64_t n = blocks < CHUNK_BLOCKS ? blocks : CHUNK_BLOCKS;

		if (!zero && read_exact(seed, bufa, n * BLOCK, hdr_bytes + pb * BLOCK) != 0) {
			say_failure("seed read error at payload block", (long long)pb);
			return -1;
		}
		if (write_exact(dev, zero ? zeros : bufa, n * BLOCK, at * BLOCK) != 0) {
			printf("datavol: write error at block %llu: %s\n", (unsigned long long)at, strerror(errno));
			return -1;
		}
		at += n;
		pb += n;
		blocks -= n;
	}
	return 0;
}

/* Read the same range back and compare it with the seed (or zeros). Returns the number of blocks that differ (or -1 on an I/O error) */
static long long
verify_range(int seed, int dev, uint64_t at, uint64_t pb, uint64_t blocks, int zero, int *reported)
{
	long long bad = 0;

	while (blocks > 0) {
		uint64_t n = blocks < CHUNK_BLOCKS ? blocks : CHUNK_BLOCKS;

		if (zero) {
			memset(bufa, 0, n * BLOCK);
		} else if (read_exact(seed, bufa, n * BLOCK, hdr_bytes + pb * BLOCK) != 0) {
			return -1;
		}
		if (read_exact(dev, bufb, n * BLOCK, at * BLOCK) != 0) {
			printf("datavol: read-back error at block %llu: %s\n", (unsigned long long)at, strerror(errno));
			return -1;
		}
		if (memcmp(bufa, bufb, n * BLOCK) != 0) {
			for (uint64_t i = 0; i < n; i++) {
				if (memcmp(bufa + i * BLOCK, bufb + i * BLOCK, BLOCK) != 0) {
					bad++;
					if ((*reported)++ < MAX_REPORTED) {
						printf("datavol: MISMATCH at volume block %llu\n", (unsigned long long)(at + i));
					}
				}
			}
		}
		at += n;
		pb += n;
		blocks -= n;
	}
	return bad;
}

int
main(int argc, char **argv, char **envp)
{
	const char *seed_path = NULL, *node = DEFAULT_NODE;
	int replace = 0, seed, dev, present, reported = 0, status = 0;
	static const char *const defaults[] = { "/hakios/share/hakios/datavol.seed", "/usr/share/hakios/datavol.seed" };
	static unsigned char zero[BLOCK], block0[BLOCK];
	uint64_t written = 0, bad = 0;
	struct stat st;
	int have_block0 = 0;

	(void)envp;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--replace") == 0) {
			replace = 1;
		} else if (strcmp(argv[i], "--node") == 0 && i + 1 < argc) {
			node = argv[++i];
		} else if (argv[i][0] != '-') {
			seed_path = argv[i];
		} else {
			printf("datavol: usage: datavol_seed [--replace] [--node NODE] [SEEDFILE]\n");
			return EXIT_FAIL;
		}
	}
	seed = -1;
	if (seed_path != NULL) {
		seed = open(seed_path, O_RDONLY, 0);
	} else {
		for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]) && seed < 0; i++) {
			seed = open(seed_path = defaults[i], O_RDONLY, 0);
		}
	}
	if (seed < 0) {
		printf("datavol: no seed file (%s): %s; nothing written\n", seed_path, strerror(errno));
		return EXIT_FAIL;
	}
	if (fstat(seed, &st) != 0 || load_seed(seed, (uint64_t)st.st_size) != 0) {
		printf("datavol: %s is not a good seed; nothing written\n", seed_path);
		return EXIT_FAIL;
	}
	printf("datavol: seed %s: %u extents, %llu blocks of data stored (the rest of the used blocks zeros), "
	    "volume %llu blocks, sha256 ok\n", seed_path, next,
	    (unsigned long long)payload_blocks, (unsigned long long)volume_blocks);

	dev = open(node, O_RDWR, 0);
	if (dev < 0) {
		printf("datavol: %s: %s; nothing written\n", node, strerror(errno));
		return EXIT_FAIL;
	}
	/*
	 * The seed's volume must be exactly the node's size: the volume's last block (its alternate header) has to be the
	 * node's last block. On the phone the node is the constant 3,129,339 blocks (drivers/board/ufs.c UFS_DATA_BLOCKS);
	 * the host test build takes the size of the file it is given.
	 */
#ifdef DATAVOL_HOST
	if (fstat(dev, &st) != 0 || (uint64_t)st.st_size != volume_blocks * BLOCK) {
		printf("datavol: %s is not the volume's size (%llu blocks); nothing written\n", node, (unsigned long long)volume_blocks);
		return EXIT_FAIL;
	}
#else
	if (volume_blocks != MAX_VOLUME) {
		printf("datavol: the seed's volume is %llu blocks, the data node is %llu; nothing written\n",
		    (unsigned long long)volume_blocks, (unsigned long long)MAX_VOLUME);
		return EXIT_FAIL;
	}
#endif
	present = volume_present(dev);
	if (present < 0) {
		printf("datavol: cannot read block 0 of %s: %s; nothing written\n", node, strerror(errno));
		return EXIT_FAIL;
	}
	if (present && !replace) {
		printf("datavol: a volume (HFS Plus signature) is already on %s; left alone (var_hfs_format=2 replaces it)\n", node);
		return EXIT_EXISTS;
	}
	if (present) {
		/* replacing: destroy the signature first, durably, so that a torn copy never looks like a volume */
		printf("datavol: replacing the volume on %s\n", node);
		if (write_exact(dev, zero, BLOCK, 0) != 0 || DV_SYNC(dev) != 0) {
			printf("datavol: could not clear block 0: %s; stopping\n", strerror(errno));
			return EXIT_FAIL;
		}
	}

	/* the body: every extent but block 0 */
	for (unsigned i = 0; i < next; i++) {
		uint64_t first = ext[i].first, n = ext[i].n, pb = ext[i].file_block;

		if (first == 0) {
			/* (a ZERO block 0 cannot make a volume, but is kept as zeros; block0 is static, so zeros already) */
			if (!ext[i].zero && read_exact(seed, block0, BLOCK, hdr_bytes + pb * BLOCK) != 0) {
				say_failure("seed read error at payload block", (long long)pb);
				return EXIT_FAIL;
			}
			have_block0 = 1;
			first++;
			pb++;
			n--;
			written++;
		}
		if (n > 0 && copy_range(seed, dev, first, pb, n, ext[i].zero) != 0) {
			printf("datavol: failed after %llu blocks; the volume is incomplete and has no signature\n",
			    (unsigned long long)written);
			return EXIT_FAIL;
		}
		written += n;
	}
	if (DV_SYNC(dev) != 0) {
		printf("datavol: DKIOCSYNCHRONIZE failed: %s\n", strerror(errno));
		return EXIT_FAIL;
	}
	if (have_block0) {
		if (write_exact(dev, block0, BLOCK, 0) != 0 || DV_SYNC(dev) != 0) {
			printf("datavol: block 0 write/sync failed: %s\n", strerror(errno));
			return EXIT_FAIL;
		}
	}

	/* read back all of it */
	for (unsigned i = 0; i < next; i++) {
		long long r = verify_range(seed, dev, ext[i].first, ext[i].file_block, ext[i].n, ext[i].zero, &reported);

		if (r < 0) {
			status = EXIT_FAIL;
			break;
		}
		bad += (uint64_t)r;
	}
	if (bad > 0 || status != 0) {
		printf("datavol: FAIL: %llu blocks written, %llu differ on read-back%s\n", (unsigned long long)written,
		    (unsigned long long)bad, status != 0 ? " (and a read error stopped the check)" : "");
		return EXIT_FAIL;
	}
	printf("datavol: OK: %llu blocks written in %u extents, synchronised, read back equal\n", (unsigned long long)written,
	    next);
	close(dev);
	close(seed);
	return 0;
}
