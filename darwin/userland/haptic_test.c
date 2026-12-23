/*
 * haptic_test: a waveform that begins while the motor rests (drivers/board/haptic_ldo.c). For a job list; boot-arg
 * haptic_trace=1, whose lines have the answer:
 *
 *   0 to 2.3 s     a waveform longer than the motor may run (haptic_ldo_max_ms, 2000): cut at 2 s, at rest until 4 s
 *   2.3 to 2.5 s   silence
 *   2.5 to 5.0 s   a second waveform: begun in the rest, still playing at its end. The motor is to run for it from 4 s
 *                  on: "write->thread awake" near 1500000 us in the second trace line, not up to a second more
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define STEP_MS 10

static int
play(int fd, unsigned ms, int16_t level)
{
	int16_t samples[48 * STEP_MS];
	int bad = 0;

	for (unsigned i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
		samples[i] = i & 1 ? (int16_t)-level : level;
	}
	for (unsigned t = 0; t < ms; t += STEP_MS) {
		bad += write(fd, samples, sizeof(samples)) != (ssize_t)sizeof(samples);
		usleep(STEP_MS * 1000);
	}
	return bad;
}

int
main(void)
{
	int fd = open("/dev/hakios-haptic", O_WRONLY | O_NONBLOCK), bad;

	if (fd < 0) {
		printf("haptic_test: FAIL no /dev/hakios-haptic\n");
		return 1;
	}
	printf("haptic_test: begins\n");
	bad = play(fd, 2300, 12000);
	bad += play(fd, 200, 0);
	printf("haptic_test: the second waveform begins, in the motor's rest\n");
	bad += play(fd, 2500, 12000);
	close(fd);
	printf("haptic_test: written, %d writes failed\n", bad);
	return bad != 0;
}
