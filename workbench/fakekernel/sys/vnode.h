#include "../fakekernel.h"
#include "uio.h"
#include "dirent.h"
/*
 * Vnodes (sys/vnode.h), as far as a driver reads files of the root (board/adsp.c): a file system of the host's, the directory
 * fake_vfs_root, is the root of this one -- /a/b is fake_vfs_root/a/b -- and read only (what the driver may do: look up, ask the size,
 * read at an offset, list a directory). With fake_vfs_root unset (the default) there is no file system at all -- no root, and a lookup
 * finds nothing -- so a driver goes the way it goes before the root is mounted.
 */
#ifndef FAKEKERNEL_SYS_VNODE_H
#define FAKEKERNEL_SYS_VNODE_H
typedef struct fake_vnode *vnode_t;
typedef struct fake_vfs_context *vfs_context_t;
#define NULLVP                          ((vnode_t)NULL)
enum vtype { VNON, VREG, VDIR };
struct vnode_attr {
	uint64_t va_data_size;
};
#define VATTR_INIT(attributes)          memset((attributes), 0, sizeof(*(attributes)))
#define VATTR_WANTED(attributes, field) ((void)(attributes))
extern const char *fake_vfs_root;       /* (fakekernel.c) */
extern int fake_vfs_vnodes;             /* the vnodes looked up and not yet given back with vnode_put() */
int fake_vfs_stat(const char *path, int *is_dir, uint64_t *size);       /* 0, or ENOENT */
int fake_vfs_read(const char *path, uint64_t offset, void *to, size_t length, size_t *got);
int fake_vfs_entry(const char *path, uint64_t index, char *name, size_t room, int *is_dir);      /* 0: the entry at `index' (from 0, "." and ".." first), 1: no more */
#define rootvnode                       (fake_vfs_root != NULL ? (vnode_t)(uintptr_t)1 : NULLVP)
struct fake_vnode {
	char path[512];
	enum vtype type;
	uint64_t size;
};
static inline vfs_context_t vfs_context_kernel(void) { return NULL; }
static inline kauth_cred_t vfs_context_ucred(vfs_context_t context __unused) { return NULL; }
static inline proc_t vfs_context_proc(vfs_context_t context __unused) { return NULL; }
static inline int
vnode_lookup(const char *path, int flags __unused, vnode_t *vnode, vfs_context_t context __unused)
{
	struct fake_vnode *found;
	int is_dir = 0;
	uint64_t size = 0;
	int error;

	if (fake_vfs_root == NULL || path[0] != '/' || strlen(path) >= sizeof(found->path)) {
		return ENOENT;
	}
	error = fake_vfs_stat(path, &is_dir, &size);
	if (error != 0) {
		return error;
	}
	found = calloc(1, sizeof(*found));
	strcpy(found->path, path);
	found->type = is_dir ? VDIR : VREG;
	found->size = size;
	*vnode = found;
	__sync_add_and_fetch(&fake_vfs_vnodes, 1);
	return 0;
}
static inline enum vtype vnode_vtype(vnode_t vnode) { return vnode->type; }
static inline int
vnode_getattr(vnode_t vnode, struct vnode_attr *attributes, vfs_context_t context __unused)
{
	attributes->va_data_size = vnode->size;
	return 0;
}
static inline int
vnode_put(vnode_t vnode)
{
	free(vnode);
	__sync_sub_and_fetch(&fake_vfs_vnodes, 1);
	return 0;
}
static inline int
vn_rdwr(enum uio_rw rw, vnode_t vnode, caddr_t base, int length, off_t offset, enum uio_seg segment __unused, int flags __unused,
    kauth_cred_t cred __unused, int *left, proc_t proc __unused)
{
	size_t got = 0;
	int error;

	if (rw != UIO_READ || vnode->type != VREG || length < 0 || offset < 0) {
		return EIO;
	}
	error = fake_vfs_read(vnode->path, (uint64_t)offset, base, (size_t)length, &got);
	if (error == 0 && left != NULL) {
		*left = length - (int)got;
	}
	return error;
}
/* the entries from the uio's offset (the index of the next one) as many as fit, Darwin's dirents, and whether that was the end */
static inline int
VNOP_READDIR(vnode_t vnode, struct uio *uio, int flags __unused, int *eof, int *items, vfs_context_t context __unused)
{
	uint64_t index = (uint64_t)uio->offset;
	char name[256];
	int is_dir, end = 0, n = 0;

	if (vnode->type != VDIR) {
		return ENOTDIR;
	}
	for (;; index++) {
		struct dirent *entry;
		size_t length, reclen;
		int error = fake_vfs_entry(vnode->path, index, name, sizeof(name), &is_dir);

		if (error < 0) {
			return EIO;
		}
		if (error == 1) {
			end = 1;
			break;
		}
		length = strlen(name);
		reclen = (offsetof(struct dirent, d_name) + length + 1 + 7) & ~(size_t)7;
		if (reclen > uio->resid) {
			break;
		}
		entry = (struct dirent *)(void *)uio->base;
		memset(entry, 0, reclen);
		entry->d_ino = index + 1;
		entry->d_seekoff = index + 1;
		entry->d_reclen = (uint16_t)reclen;
		entry->d_namlen = (uint16_t)length;
		entry->d_type = is_dir ? 4 : 8;
		memcpy(entry->d_name, name, length);
		uio->base += reclen;
		uio->resid -= reclen;
		n++;
	}
	uio->offset = (off_t)index;
	*eof = end;
	if (items != NULL) {
		*items = n;
	}
	return 0;
}
#endif
