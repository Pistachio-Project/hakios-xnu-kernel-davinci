/*
 * The plug-in's disk cache of stitched Metal libraries (HakiosMetalCA.m: -newLibraryWithStitchedDescriptor:).
 *
 * A stitched library is made by Metal's compiler service (MTLCompilerService), which costs seconds of big-core CPU per run
 * for the same three CoreImage graphs again at every boot. What is kept here is the .metallib the service's answer comes to,
 * under a key built from everything the descriptor says, and rebuilt with -newLibraryWithData: at the next request.
 *
 * One file per key, DIR/HEX.stitch, HEX being 128 bits of the key's hash:
 *     u32 magic "HSC1", u32 format, u32 key length, u32 data length, u64 checksum of key and data, the key, the data.
 * The key is kept whole and compared whole on a load, so two descriptors that hash alike are not taken for one another;
 * the hash only names the file. Written whole to a temporary name and renamed, as the stage cache is; a file is read only
 * when it is this user's or root's and no one else may write it. The directory is bounded (files and bytes), the least
 * recently used going first.
 *
 * Plain C, with no Objective-C: the plug-in compiles it, and the host's tests (tests/stitch_cache_test.cpp) include it.
 */
#ifndef STITCH_CACHE_H
#define STITCH_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BUMP when what a cached library means can change (the key's inputs, the file's layout, how a library is rebuilt) */
#define STITCH_CACHE_VERSION "s1"
#define STITCH_CACHE_FORMAT 1u
#define STITCH_CACHE_MAX_FILES 48u
#define STITCH_CACHE_MAX_BYTES (24u << 20)       /* the directory's total */
#define STITCH_CACHE_MAX_ENTRY (8u << 20)        /* one library's metallib */
#define STITCH_CACHE_MAX_KEY (1u << 20)

/* a key being built: length-prefixed fields, so that no two sequences of fields give one byte string */
struct stitch_key {
	uint8_t *bytes;
	size_t length, capacity;
	int failed;                              /* an allocation or a size limit failed: the key must not be used */
};

void stitch_key_init(struct stitch_key *k);
void stitch_key_free(struct stitch_key *k);
void stitch_key_str(struct stitch_key *k, const char *s);                    /* a string (NULL is not the empty string) */
void stitch_key_u64(struct stitch_key *k, uint64_t v);
void stitch_key_bytes(struct stitch_key *k, const void *p, size_t n);        /* the bytes' length and 128-bit hash */

/* the 128-bit hash (FNV-1a, two seeds) of N bytes, and its 32 hex digits + NUL */
void stitch_hash(const void *p, size_t n, uint64_t out[2]);
void stitch_hex(const uint64_t h[2], char out[33]);

/*
 * DIR is the cache directory (the plug-in's per-user one); the stitched files go in DIR/stitched, made 0700 when missing and
 * used only when it is a directory (not a link) of this user. 0 on success.
 */
int stitch_cache_dir(const char *dir, char *out, size_t size);

/* 0 and a malloc'd copy of the library (*DATA, *LENGTH) when there is a believed file for KEY; -1 otherwise (*WHY: "nofile", ...) */
int stitch_cache_load(const char *stitched_dir, const struct stitch_key *key, uint8_t **data, size_t *length, const char **why);

/* writes KEY's library atomically, then trims the directory to the limits; 0, or -1 with errno set */
int stitch_cache_save(const char *stitched_dir, const struct stitch_key *key, const void *data, size_t length);

/* removes the least recently used files until at most MAX_FILES and MAX_BYTES stay, and stale temporary files; the count removed */
int stitch_cache_trim(const char *stitched_dir, unsigned max_files, uint64_t max_bytes);

#ifdef __cplusplus
}
#endif

#endif
