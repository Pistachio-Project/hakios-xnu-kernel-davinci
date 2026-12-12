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

/*
 * The in-process memo of specialised functions (HakiosMetalCA.m: -newFunctionWithName:constantValues:error:) keys its entries
 * with the same builder: the library (a pointer the memo holds a retain on), the function's name, then each constant the
 * function declares in the library's order, either given (its index, its data type and the value's bytes) or not given.
 */
void stitch_fn_key_begin(struct stitch_key *k, uintptr_t library, const char *name);
int stitch_fn_key_value(struct stitch_key *k, uint64_t index, uint64_t type, const void *bytes, size_t length);   /* bytes NULL: not given; -1 for a value over 16 bytes */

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

/*
 * The specialisation replay's recipes (HakiosMetalCA.m): what a process asked -newFunctionWithName:constantValues:error: or
 * -newFunctionWithDescriptor:error: for, kept in DIR/functions/PROCESS.list so that the next boot can ask for the same
 * functions in the background, on a worker, before a frame waits for MTLCompilerService to specialise them. A recipe is the
 * function's AIR hash (its library's identity), its name, the descriptor's specializedName and options, and every constant
 * the function declares (index, data type, and the value's bytes or "not given"). The file:
 *     u32 magic "HFR1", u32 format, u32 count, u32 payload bytes, u64 checksum of build and payload, char build[32], the recipes, each
 *     as its fixed part (up to the constants) and its given constants only.
 * Written whole to a temporary name and renamed; read only when it is this user's or root's, no one else may write it, the
 * OS build is the one that wrote it and the checksum holds. The build is in the file's header: a file another OS build wrote is
 * not believed (fn_recipes_load: "OS-BUILD") and the first save of the new build replaces it, so a new build starts fresh.
 * Within one build nothing is aged out (FN_RECIPE_MAX_AGE 0: a recipe a run happened not to use for some boots is still the
 * next run's, the workload of one hands-on run not being the next's); the store is capped at FN_RECIPE_MAX, and when full the
 * recipe unused for the most boots (age, saturating at 255) is the one replaced. boot-arg metal_fn_age=N (N > 0) brings the old
 * pruning back: a recipe not used by a live call for N boots goes.
 */
#define FN_RECIPE_FORMAT 2u
#define FN_RECIPE_MAX 1024u
#define FN_RECIPE_CONSTS 64u            /* constants GIVEN (the others are the function's own defaults: not stored) */
#define FN_RECIPE_NAME 120u
#define FN_RECIPE_MAX_AGE 0u            /* boots unused before a recipe goes; 0: never (within one OS build); metal_fn_age=N overrides */

struct fn_recipe_const {
	uint16_t index, type;
	uint8_t length;
	uint8_t bytes[16];
	uint8_t pad;
};

struct fn_recipe {
	uint8_t kind;                   /* 0: constantValues:error:, 1: a descriptor */
	uint8_t age;                    /* boots since a live call used it (not part of the identity) */
	uint8_t nconst;                 /* constants given (c[0..nconst)) */
	uint8_t ndecl;                  /* constants the function declares (the library's function must declare as many) */
	uint32_t seq;                   /* order of first use in the boot that last used it (not part of the identity); 0: unknown */
	uint64_t options;
	uint8_t air[16];
	char name[FN_RECIPE_NAME];
	char spec[FN_RECIPE_NAME];
	struct fn_recipe_const c[FN_RECIPE_CONSTS];
};

/* 1 when A and B are the same request (age aside) */
int fn_recipe_same(const struct fn_recipe *a, const struct fn_recipe *b);

/* DIR/SUB, made 0700 when missing and used only when it is this user's directory (stitch_cache_dir is SUB "stitched") */
int stitch_cache_subdir(const char *dir, const char *sub, char *out, size_t size);

/* writes N recipes (at most FN_RECIPE_MAX) of PROCESS into FUNCTIONS_DIR/PROCESS.list; 0, or -1 with errno set */
int fn_recipes_save(const char *functions_dir, const char *process, const char *build, const struct fn_recipe *list, uint32_t n);

/* 0, and a malloc'd list (*N may be 0) when the file is believed; -1 otherwise (*WHY) */
int fn_recipes_load(const char *functions_dir, const char *process, const char *build, struct fn_recipe **list, uint32_t *n, const char **why);

#ifdef __cplusplus
}
#endif

#endif
