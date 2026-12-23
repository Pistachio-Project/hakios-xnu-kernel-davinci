/*
 * Who may open the microphone and camera nodes (drivers/board/one_reader.h, included unchanged): root, and the system's own
 * programs one at a time; an app is refused; a program that died with the node open leaves its place free. The processes
 * are the fake kernel's: fake_pid is the caller, fake_other_pid the one other that is alive (0: none), fake_uid the user,
 * fake_platform whether the caller is a system program.
 *
 *   one_reader_test SCENARIO      one scenario a process (no argument: the names)
 */
#include "fakekernel.h"
#include "board/one_reader.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the program with pid `pid' is a system program (platform binary) or an app, and is alive or not */
static void
as(int pid, int platform, int root)
{
	fake_pid = pid;
	fake_platform = platform;
	fake_uid = root ? 0 : 501;
}

static void
sc_one_at_a_time(void)
{
	as(100, 1, 0);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-mic") == 0, "the first system program was refused");
	as(200, 1, 0);
	fake_other_pid = 100;                   /* the first is alive */
	CHECK(reader_open("/dev/hakios-mic") == EBUSY, "a second program opened a device the first has open");
	as(100, 1, 0);
	fake_other_pid = 200;
	CHECK(reader_open("/dev/hakios-mic") == 0, "the refused program took the place of the one that has the device");
}

static void
sc_close_frees(void)
{
	as(100, 1, 0);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-camera") == 0, "the first system program was refused");
	reader_close();
	as(200, 1, 0);
	fake_other_pid = 100;
	CHECK(reader_open("/dev/hakios-camera") == 0, "the device is still held after its node was closed");
}

/* the reader died without its close: the program is gone, so its place is free */
static void
sc_dead_reader_frees(void)
{
	as(100, 1, 0);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-mic") == 0, "the first system program was refused");
	as(200, 1, 0);
	fake_other_pid = 0;                     /* pid 100 is gone */
	CHECK(reader_open("/dev/hakios-mic") == 0, "a dead reader keeps the device from every other program");
}

/* the program that has it may open it again */
static void
sc_same_program_again(void)
{
	as(100, 1, 0);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-mic") == 0, "first open");
	CHECK(reader_open("/dev/hakios-mic") == 0, "the program that has the device could not open it again");
}

/* an app is refused, and does not take the device's place */
static void
sc_app_refused(void)
{
	as(300, 0, 0);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-mic") == EPERM, "an app was let open the microphone");
	as(200, 1, 0);
	CHECK(reader_open("/dev/hakios-mic") == 0, "a refused app took the device's place");
}

/* root may open it at any time, and does not take the place from the system programs */
static void
sc_root_not_counted(void)
{
	as(400, 0, 1);
	fake_other_pid = 0;
	CHECK(reader_open("/dev/hakios-mic") == 0, "root was refused");
	fake_other_pid = 400;                   /* root is still running */
	as(200, 1, 0);
	CHECK(reader_open("/dev/hakios-mic") == 0, "root took the place of the system program");
	as(100, 1, 0);
	fake_other_pid = 200;
	CHECK(reader_open("/dev/hakios-mic") == EBUSY, "the second system program got the device with root's open");
}

int
main(int argc, char **argv)
{
	static const char *const names[] = {
		"one_at_a_time", "close_frees", "dead_reader_frees", "same_program_again", "app_refused", "root_not_counted",
	};
	const char *which = argc > 1 ? argv[1] : NULL;

	if (which == NULL) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			printf("%s\n", names[i]);
		}
		return 0;
	}
	if (strcmp(which, "one_at_a_time") == 0) sc_one_at_a_time();
	else if (strcmp(which, "close_frees") == 0) sc_close_frees();
	else if (strcmp(which, "dead_reader_frees") == 0) sc_dead_reader_frees();
	else if (strcmp(which, "same_program_again") == 0) sc_same_program_again();
	else if (strcmp(which, "app_refused") == 0) sc_app_refused();
	else if (strcmp(which, "root_not_counted") == 0) sc_root_not_counted();
	else {
		fprintf(stderr, "no scenario %s\n", which);
		return 2;
	}
	fprintf(stderr, "%s: %s\n", which, failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
