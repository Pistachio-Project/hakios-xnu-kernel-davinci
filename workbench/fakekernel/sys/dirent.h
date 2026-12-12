#include "../fakekernel.h"
/* A directory entry as the kernel's file systems give it (sys/dirent.h: Darwin's, not the host's <dirent.h>) */
#ifndef FAKEKERNEL_SYS_DIRENT_H
#define FAKEKERNEL_SYS_DIRENT_H
struct dirent {
	uint64_t d_ino;
	uint64_t d_seekoff;
	uint16_t d_reclen;
	uint16_t d_namlen;
	uint8_t d_type;
	char d_name[1024];
};
#endif
