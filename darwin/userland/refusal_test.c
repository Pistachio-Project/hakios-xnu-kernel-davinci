/*
 * refusal_test: what a program that is not the system's is refused (drivers/board/one_reader.h, MiniIOSurface.cpp's
 * callerMayUse()): the microphone, the camera, and surfaces it does not hold. For a job list, as root:
 *
 *   refusal_test     says a "refusal_test: PASS" or "FAIL" line for each
 *
 * It is one only with a team identifier in its signature (root26-darwin.sh gives it one) and boot-arg third_party_apps=1,
 * and as mobile, which it becomes itself. mic=4 for the microphone's node; without a node that check is said to be skipped.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SURFACES        16384   /* MiniIOSurface.cpp: MINISURF_TABLE_SIZE */

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define CS_OPS_STATUS   0
#define CS_PLATFORM     0x04000000

static void
device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK), error = errno;

	if (fd >= 0) {
		close(fd);
		printf("refusal_test: FAIL %s: opened\n", path);
	} else if (error == ENOENT) {
		printf("refusal_test: SKIPPED %s: no such node in this boot\n", path);
	} else {
		printf("refusal_test: %s %s: %s\n", error == EPERM ? "PASS" : "FAIL", path, strerror(error));
	}
}

int
main(void)
{
	const int32_t n[3] = { 64, 64, 4 };
	const void *keys[3] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement }, *values[3];
	uint32_t flags = 0, mine_id;
	IOSurfaceRef mine, again;
	int foreign = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (setgid(501) != 0 || setuid(501) != 0) {
		printf("refusal_test: FAIL not mobile: %s\n", strerror(errno));
		return 1;
	}
	if (csops(0, CS_OPS_STATUS, &flags, sizeof(flags)) != 0 || (flags & CS_PLATFORM) != 0) {
		printf("refusal_test: FAIL this is one of the system's programs (flags %#x): third_party_apps=1? nothing is tested\n", flags);
		return 1;
	}
	printf("refusal_test: user %d, signature flags %#x: not one of the system's programs\n", getuid(), flags);
	device("/dev/hakios-mic");
	device("/dev/hakios-camera");
	for (int i = 0; i < 3; i++) {
		values[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &n[i]);
	}
	mine = IOSurfaceCreate(CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
	if (mine == NULL) {
		printf("refusal_test: FAIL no surface of its own can be made\n");
		return 1;
	}
	mine_id = IOSurfaceGetID(mine);
	again = IOSurfaceLookup(mine_id);
	printf("refusal_test: %s its own surface %u is %sfound by its number\n", again != NULL ? "PASS" : "FAIL", mine_id,
	    again != NULL ? "" : "NOT ");
	for (uint32_t id = 1; id < SURFACES; id++) {
		IOSurfaceRef s = id != mine_id ? IOSurfaceLookup(id) : NULL;

		if (s != NULL) {
			if (foreign++ < 8) {
				printf("refusal_test: surface %u of somebody else: %zux%zu\n", id, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s));
			}
			CFRelease(s);
		}
	}
	printf("refusal_test: %s %d surfaces of others found by number (1 to %d tried)\n", foreign == 0 ? "PASS" : "FAIL", foreign, SURFACES - 1);
	return 0;
}
