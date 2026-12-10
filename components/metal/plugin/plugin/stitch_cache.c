/* The disk cache of stitched libraries: see stitch_cache.h. */
#include "stitch_cache.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
stitch_cache_dir(const char *dir, char *out, size_t size)
{
	struct stat st;

	if (dir == NULL || dir[0] == '\0' || snprintf(out, size, "%s/stitched", dir) >= (int)size) return -1;
	mkdir(out, 0700);
	if (lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return -1;
	if ((st.st_mode & 07077) != 0 && chmod(out, 0700) != 0) return -1;
	return access(out, W_OK | X_OK) == 0 ? 0 : -1;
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
