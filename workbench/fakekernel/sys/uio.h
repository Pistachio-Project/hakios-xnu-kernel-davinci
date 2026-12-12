#include "../fakekernel.h"
/*
 * What a driver reads a directory through (VNOP_READDIR, board/adsp.c): a uio of one buffer of the kernel's own, in a buffer the
 * driver gives (the real one is built in it, here the same struct uio of fakekernel.h, aligned inside the bytes that are given).
 */
#ifndef FAKEKERNEL_SYS_UIO_H
#define FAKEKERNEL_SYS_UIO_H
enum uio_rw { UIO_READ, UIO_WRITE };
enum uio_seg { UIO_USERSPACE, UIO_SYSSPACE };
typedef struct uio *uio_t;
#define UIO_SIZEOF(iovcount)            (sizeof(struct uio) + 8)
#define CAST_USER_ADDR_T(pointer)       ((uint64_t)(uintptr_t)(pointer))
static inline uio_t
uio_createwithbuffer(int iovcount __unused, off_t offset, enum uio_seg segment __unused, enum uio_rw rw __unused, void *buffer,
    size_t size __unused)
{
	uio_t uio = (uio_t)(((uintptr_t)buffer + 7) & ~(uintptr_t)7);

	memset(uio, 0, sizeof(*uio));
	uio->offset = offset;
	return uio;
}
static inline int
uio_addiov(uio_t uio, uint64_t base, size_t length)
{
	uio->base = (char *)(uintptr_t)base;
	uio->resid = length;
	return 0;
}
#endif
