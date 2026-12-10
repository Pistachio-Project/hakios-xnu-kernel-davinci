/* The disk cache of stitched libraries: see stitch_cache.h. */
#include "stitch_cache.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAGIC 0x31435348u   /* "HSC1" */

void
stitch_hash(const void *p, size_t n, uint64_t out[2])
{
	const uint8_t *b = (const uint8_t *)p;
	uint64_t h0 = 0xcbf29ce484222325ull, h1 = 0x84222325cbf29ce4ull ^ 0x9e3779b97f4a7c15ull;

	for (size_t i = 0; i < n; i++) {
		h0 = (h0 ^ b[i]) * 0x100000001b3ull;
		h1 = (h1 ^ (uint64_t)(b[i] + 1u)) * 0x100000001b3ull;
		h1 ^= h1 >> 29;
	}
	out[0] = h0 ^ (uint64_t)n;
	out[1] = h1;
}

void
stitch_hex(const uint64_t h[2], char out[33])
{
	snprintf(out, 33, "%016llx%016llx", (unsigned long long)h[0], (unsigned long long)h[1]);
}

void
stitch_key_init(struct stitch_key *k)
{
	memset(k, 0, sizeof(*k));
}

void
stitch_key_free(struct stitch_key *k)
{
	free(k->bytes);
	memset(k, 0, sizeof(*k));
}

static void
key_put(struct stitch_key *k, const void *p, size_t n)
{
	if (k->failed) return;
	if (k->length + n > STITCH_CACHE_MAX_KEY) {
		k->failed = 1;
		return;
	}
	if (k->length + n > k->capacity) {
		size_t cap = k->capacity != 0 ? k->capacity : 256;
		uint8_t *grown;

		while (cap < k->length + n) cap *= 2;
		grown = (uint8_t *)realloc(k->bytes, cap);
		if (grown == NULL) {
			k->failed = 1;
			return;
		}
		k->bytes = grown;
		k->capacity = cap;
	}
	if (n != 0) memcpy(k->bytes + k->length, p, n);
	k->length += n;
}

void
stitch_key_u64(struct stitch_key *k, uint64_t v)
{
	uint8_t tag = 'u';

	key_put(k, &tag, 1);
	key_put(k, &v, sizeof(v));
}

void
stitch_key_str(struct stitch_key *k, const char *s)
{
	uint8_t tag = s != NULL ? 's' : 'n';
	uint64_t n = s != NULL ? strlen(s) : 0;

	key_put(k, &tag, 1);
	key_put(k, &n, sizeof(n));
	if (n != 0) key_put(k, s, (size_t)n);
}

void
stitch_key_bytes(struct stitch_key *k, const void *p, size_t n)
{
	uint8_t tag = 'b';
	uint64_t h[2], len = n;

	stitch_hash(p, n, h);
	key_put(k, &tag, 1);
	key_put(k, &len, sizeof(len));
	key_put(k, h, sizeof(h));
}

int
stitch_cache_subdir(const char *dir, const char *sub, char *out, size_t size)
{
	struct stat st;

	if (dir == NULL || dir[0] == '\0' || snprintf(out, size, "%s/%s", dir, sub) >= (int)size) return -1;
	mkdir(out, 0700);
	if (lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return -1;
	if ((st.st_mode & 07077) != 0 && chmod(out, 0700) != 0) return -1;
	return access(out, W_OK | X_OK) == 0 ? 0 : -1;
}

int
stitch_cache_dir(const char *dir, char *out, size_t size)
{
	return stitch_cache_subdir(dir, "stitched", out, size);
}

static int
entry_path(const char *dir, const struct stitch_key *key, char *out, size_t size)
{
	uint64_t h[2];
	char hex[33];

	stitch_hash(key->bytes, key->length, h);
	stitch_hex(h, hex);
	return snprintf(out, size, "%s/%s.stitch", dir, hex) < (int)size ? 0 : -1;
}

static uint64_t
checksum(const void *key, size_t klen, const void *data, size_t dlen)
{
	uint64_t h[2], h2[2];

	stitch_hash(key, klen, h);
	stitch_hash(data, dlen, h2);
	return h[0] ^ (h2[0] * 0x9e3779b97f4a7c15ull) ^ h2[1];
}

int
stitch_cache_load(const char *dir, const struct stitch_key *key, uint8_t **data, size_t *length, const char **why)
{
	char path[512];
	uint32_t head[4];
	uint64_t sum;
	struct stat st;
	uint8_t *kbuf = NULL, *dbuf = NULL;
	int fd;
	const char *reason = "nofile";

	*data = NULL;
	*length = 0;
	if (key->failed || key->bytes == NULL || entry_path(dir, key, path, sizeof(path)) != 0) {
		*why = "nokey";
		return -1;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		*why = reason;
		return -1;
	}
	reason = "FILE-NOT-BELIEVED";
	/* (this user's or root's, and no one else's to write: a file another user could have written is machine code of theirs) */
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
	    (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 || st.st_size < (off_t)(sizeof(head) + sizeof(sum))) goto bad;
	if (read(fd, head, sizeof(head)) != (ssize_t)sizeof(head) || read(fd, &sum, sizeof(sum)) != (ssize_t)sizeof(sum)) goto bad;
	if (head[0] != MAGIC || head[1] != STITCH_CACHE_FORMAT || head[2] != key->length || head[3] == 0 ||
	    head[3] > STITCH_CACHE_MAX_ENTRY ||
	    (uint64_t)st.st_size != sizeof(head) + sizeof(sum) + (uint64_t)head[2] + head[3]) goto bad;
	kbuf = (uint8_t *)malloc(head[2]);
	dbuf = (uint8_t *)malloc(head[3]);
	if (kbuf == NULL || dbuf == NULL) goto bad;
	if (read(fd, kbuf, head[2]) != (ssize_t)head[2] || read(fd, dbuf, head[3]) != (ssize_t)head[3]) goto bad;
	if (memcmp(kbuf, key->bytes, key->length) != 0) {
		reason = "KEY-DIFFERS";
		goto bad;
	}
	if (sum != checksum(kbuf, head[2], dbuf, head[3])) {
		reason = "CHECKSUM";
		goto bad;
	}
	close(fd);
	free(kbuf);
	utimes(path, NULL);         /* least recently used goes first */
	*data = dbuf;
	*length = head[3];
	return 0;
bad:
	close(fd);
	free(kbuf);
	free(dbuf);
	*why = reason;
	return -1;
}

int
stitch_cache_save(const char *dir, const struct stitch_key *key, const void *data, size_t length)
{
	char path[512], tmp[560];
	uint32_t head[4];
	uint64_t sum;
	int fd;
	int ok;

	if (key->failed || key->bytes == NULL || data == NULL || length == 0 || length > STITCH_CACHE_MAX_ENTRY) {
		errno = EINVAL;
		return -1;
	}
	if (entry_path(dir, key, path, sizeof(path)) != 0 ||
	    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid()) >= (int)sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	head[0] = MAGIC;
	head[1] = STITCH_CACHE_FORMAT;
	head[2] = (uint32_t)key->length;
	head[3] = (uint32_t)length;
	sum = checksum(key->bytes, key->length, data, length);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0600);
	if (fd < 0 && errno == EEXIST) {
		unlink(tmp);
		fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0600);
	}
	if (fd < 0) return -1;
	ok = write(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && write(fd, &sum, sizeof(sum)) == (ssize_t)sizeof(sum) &&
	     write(fd, key->bytes, key->length) == (ssize_t)key->length && write(fd, data, length) == (ssize_t)length;
	if (close(fd) != 0) ok = 0;
	if (!ok || rename(tmp, path) != 0) {
		int e = errno != 0 ? errno : EIO;

		unlink(tmp);
		errno = e;
		return -1;
	}
	stitch_cache_trim(dir, STITCH_CACHE_MAX_FILES, STITCH_CACHE_MAX_BYTES);
	return 0;
}

struct entry {
	char name[64];
	time_t mtime;
	uint64_t size;
};

static int
by_age(const void *a, const void *b)
{
	const struct entry *x = (const struct entry *)a, *y = (const struct entry *)b;

	return x->mtime < y->mtime ? -1 : x->mtime > y->mtime ? 1 : strcmp(x->name, y->name);
}

int
stitch_cache_trim(const char *dir, unsigned max_files, uint64_t max_bytes)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	struct entry *list = NULL;
	size_t n = 0, cap = 0;
	uint64_t total = 0;
	int removed = 0;
	size_t gone = 0;
	time_t now = time(NULL);

	if (d == NULL) return 0;
	while ((e = readdir(d)) != NULL) {
		char path[640];
		struct stat st;
		size_t len = strlen(e->d_name);
		int stitch = len > 7 && strcmp(e->d_name + len - 7, ".stitch") == 0;
		int tmp = len > 4 && strcmp(e->d_name + len - 4, ".tmp") == 0;

		if ((!stitch && !tmp) || len >= sizeof(list->name) || snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
		if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
		if (tmp) {
			if (now - st.st_mtime > 600 && unlink(path) == 0) removed++;   /* a write that died */
			continue;
		}
		if (n == cap) {
			struct entry *grown = (struct entry *)realloc(list, (cap = cap != 0 ? cap * 2 : 32) * sizeof(*list));

			if (grown == NULL) break;
			list = grown;
		}
		memcpy(list[n].name, e->d_name, len + 1);
		list[n].mtime = st.st_mtime;
		list[n].size = (uint64_t)st.st_size;
		total += list[n].size;
		n++;
	}
	closedir(d);
	if (n != 0) qsort(list, n, sizeof(*list), by_age);
	for (size_t i = 0; i < n && (n - gone > max_files || total > max_bytes); i++) {
		char path[640];

		snprintf(path, sizeof(path), "%s/%s", dir, list[i].name);
		if (unlink(path) == 0) {
			total -= list[i].size;
			removed++;
			gone++;
		}
	}
	free(list);
	return removed;
}

void
stitch_fn_key_begin(struct stitch_key *k, uintptr_t library, const char *name)
{
	stitch_key_str(k, "fn1");
	stitch_key_u64(k, (uint64_t)library);
	stitch_key_str(k, name);
}

int
stitch_fn_key_value(struct stitch_key *k, uint64_t index, uint64_t type, const void *bytes, size_t length)
{
	uint64_t bits[2] = { 0, 0 };

	if (bytes != NULL && length > sizeof(bits)) return -1;   /* exact bytes only (up to a 4-component 32-bit vector): wider makes the call unkeyable */
	stitch_key_u64(k, index);
	stitch_key_u64(k, type);
	stitch_key_u64(k, bytes != NULL ? 1 : 0);
	if (bytes != NULL) {
		memcpy(bits, bytes, length);
		stitch_key_u64(k, length);
		stitch_key_u64(k, bits[0]);
		stitch_key_u64(k, bits[1]);
	}
	return 0;
}

#define RECIPE_MAGIC 0x31524648u   /* "HFR1" */

#define RECIPE_FIXED offsetof(struct fn_recipe, c)

int
fn_recipe_same(const struct fn_recipe *a, const struct fn_recipe *b)
{
	if (a->kind != b->kind || a->nconst != b->nconst || a->ndecl != b->ndecl || a->options != b->options ||
	    memcmp(a->air, b->air, sizeof(a->air)) != 0 || memcmp(a->name, b->name, sizeof(a->name)) != 0 ||
	    memcmp(a->spec, b->spec, sizeof(a->spec)) != 0) return 0;
	return a->nconst <= FN_RECIPE_CONSTS && memcmp(a->c, b->c, a->nconst * sizeof(a->c[0])) == 0;
}

static int
recipe_path(const char *dir, const char *process, char *out, size_t size)
{
	if (process == NULL || process[0] == '\0') return -1;
	for (const char *p = process; *p != '\0'; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_')) return -1;
	}
	return snprintf(out, size, "%s/%s.list", dir, process) < (int)size ? 0 : -1;
}

static void
recipe_build(char out[32], const char *build)
{
	memset(out, 0, 32);
	if (build != NULL) strncpy(out, build, 31);
}

int
fn_recipes_save(const char *dir, const char *process, const char *build, const struct fn_recipe *list, uint32_t n)
{
	char path[512], tmp[560], b[32];
	uint32_t head[4];
	uint64_t sum;
	uint8_t *payload, *p;
	size_t total = 0;
	int fd, ok;

	if (n > FN_RECIPE_MAX || recipe_path(dir, process, path, sizeof(path)) != 0 || snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid()) >= (int)sizeof(tmp)) {
		errno = EINVAL;
		return -1;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (list[i].nconst > FN_RECIPE_CONSTS) {
			errno = EINVAL;
			return -1;
		}
		total += RECIPE_FIXED + list[i].nconst * sizeof(list[i].c[0]);
	}
	payload = (uint8_t *)malloc(total != 0 ? total : 1);
	if (payload == NULL) return -1;
	for (uint32_t i = 0, o = 0; i < n; i++) {
		size_t len = RECIPE_FIXED + list[i].nconst * sizeof(list[i].c[0]);

		memcpy(payload + o, &list[i], len);
		o += (uint32_t)len;
	}
	p = payload;
	recipe_build(b, build);
	head[0] = RECIPE_MAGIC;
	head[1] = FN_RECIPE_FORMAT;
	head[2] = n;
	head[3] = (uint32_t)total;
	sum = checksum(b, 32, p, total);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0600);
	if (fd < 0 && errno == EEXIST) {
		unlink(tmp);
		fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0600);
	}
	if (fd < 0) {
		free(payload);
		return -1;
	}
	ok = write(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && write(fd, &sum, sizeof(sum)) == (ssize_t)sizeof(sum) &&
	     write(fd, b, 32) == 32 && (total == 0 || write(fd, p, total) == (ssize_t)total);
	free(payload);
	if (close(fd) != 0) ok = 0;
	if (!ok || rename(tmp, path) != 0) {
		int e = errno != 0 ? errno : EIO;

		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}

int
fn_recipes_load(const char *dir, const char *process, const char *build, struct fn_recipe **list, uint32_t *n, const char **why)
{
	char path[512], b[32], got[32];
	uint32_t head[4];
	uint64_t sum;
	struct stat st;
	struct fn_recipe *buf = NULL;
	uint8_t *payload = NULL;
	size_t o = 0;
	int fd;
	const char *reason = "nofile";

	*list = NULL;
	*n = 0;
	if (recipe_path(dir, process, path, sizeof(path)) != 0) {
		*why = "noname";
		return -1;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		*why = reason;
		return -1;
	}
	reason = "FILE-NOT-BELIEVED";
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
	    st.st_size < (off_t)(sizeof(head) + sizeof(sum) + 32)) goto bad;
	if (read(fd, head, sizeof(head)) != (ssize_t)sizeof(head) || read(fd, &sum, sizeof(sum)) != (ssize_t)sizeof(sum) || read(fd, got, 32) != 32) goto bad;
	if (head[0] != RECIPE_MAGIC || head[1] != FN_RECIPE_FORMAT || head[2] > FN_RECIPE_MAX ||
	    head[3] > FN_RECIPE_MAX * sizeof(struct fn_recipe) || (uint64_t)st.st_size != sizeof(head) + sizeof(sum) + 32 + (uint64_t)head[3]) goto bad;
	recipe_build(b, build);
	if (memcmp(b, got, 32) != 0) {
		reason = "OS-BUILD";
		goto bad;
	}
	payload = (uint8_t *)malloc(head[3] != 0 ? head[3] : 1);
	buf = (struct fn_recipe *)calloc(head[2] != 0 ? head[2] : 1, sizeof(*buf));
	if (payload == NULL || buf == NULL || (head[3] != 0 && read(fd, payload, head[3]) != (ssize_t)head[3])) goto bad;
	if (sum != checksum(b, 32, payload, head[3])) {
		reason = "CHECKSUM";
		goto bad;
	}
	reason = "RECIPE";
	for (uint32_t i = 0; i < head[2]; i++) {   /* each recipe is read with its length checked: nothing out of bounds is believed */
		size_t len;

		if (head[3] - o < RECIPE_FIXED) goto bad;
		memcpy(&buf[i], payload + o, RECIPE_FIXED);
		if (buf[i].nconst > FN_RECIPE_CONSTS || (len = RECIPE_FIXED + buf[i].nconst * sizeof(buf[i].c[0])) > head[3] - o ||
		    memchr(buf[i].name, 0, sizeof(buf[i].name)) == NULL || memchr(buf[i].spec, 0, sizeof(buf[i].spec)) == NULL) goto bad;
		memcpy(buf[i].c, payload + o + RECIPE_FIXED, len - RECIPE_FIXED);
		for (unsigned j = 0; j < buf[i].nconst; j++) {
			if (buf[i].c[j].length > sizeof(buf[i].c[j].bytes)) goto bad;
		}
		o += len;
	}
	if (o != head[3]) goto bad;
	close(fd);
	free(payload);
	*list = buf;
	*n = head[2];
	return 0;
bad:
	close(fd);
	free(buf);
	free(payload);
	*why = reason;
	return -1;
}
