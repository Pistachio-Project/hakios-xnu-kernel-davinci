/*
 * Who may open a device that hears or sees (/dev/hakios-mic, /dev/hakios-camera): root and the system's own programs, and of
 * those that are not root one at a time.
 */
#ifndef HAKIOS_ONE_READER_H
#define HAKIOS_ONE_READER_H

#include <kern/locks.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>

static LCK_GRP_DECLARE(reader_lock_group, "hakios-reader");
static LCK_MTX_DECLARE(reader_lock, &reader_lock_group);
static int reader_pid;                  /* the program that has the device open, 0: none (or root) */

static int
reader_open(const char *device)
{
	int me = proc_selfpid(), error = 0;

	if (suser(kauth_cred_get(), NULL) == 0) {
		return 0;
	}
	if (!csproc_get_platform_binary(current_proc())) {
		printf("%s: pid %d may not open it: not one of the system's programs\n", device, me);
		return EPERM;
	}
	lck_mtx_lock(&reader_lock);
	if (reader_pid != 0 && reader_pid != me) {
		proc_t reader = proc_find(reader_pid);

		if (reader != NULL) {
			proc_rele(reader);
			error = EBUSY;
		}
	}
	if (error == 0) {
		reader_pid = me;        /* (the one before gone: its process ended without the node's last close) */
	}
	lck_mtx_unlock(&reader_lock);
	if (error != 0) {
		printf("%s: pid %d may not open it: another program has it open\n", device, me);
	}
	return error;
}

/* (the node's last close) */
static void
reader_close(void)
{
	lck_mtx_lock(&reader_lock);
	reader_pid = 0;
	lck_mtx_unlock(&reader_lock);
}

#endif /* HAKIOS_ONE_READER_H */
