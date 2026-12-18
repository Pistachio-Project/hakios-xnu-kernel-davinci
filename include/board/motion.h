/*
 * The phone's motion state, fed from a second source: the audio DSP's sensors (drivers/board/adsp.c, boot-arg
 * adsp_see=2 and adsp_see_hid=N, both 2 by default on the davinci; drivers/board/imu.c keeps the state and says it to Darwin as hw.sensors.*).
 */
#ifndef _SYS_BOARD_MOTION_H
#define _SYS_BOARD_MOTION_H

#include <stdbool.h>
#include <stdint.h>

/*
 * One sample, on Darwin's axes (+x right, +y up, +z out of the screen) and in milli-g, as Darwin's motion APIs have it:
 * a phone face up on a table reads about (0, 0, -1000). RATE, if not NULL, the gyroscope's rates in milli-rad/s on the same
 * axes. PUBLISH: also put the sample out (hw.sensors.sample); a sample that is not, only feeds the orientation. Does nothing
 * unless adsp_see_hid=N is taken; never waits.
 */
void hakios_motion_push(const int32_t mg[3], const int32_t rate[3], bool publish);

/*
 * How far the DSP's sensors are taken when the boot-args say nothing: 2 (adsp_see=2 and adsp_see_hid=2, the whole way to backboardd's
 * orientation manager) on a board whose audio DSP is the SM7150's and is on (the davinci; board/adsp.c, sm7150_default()), 0 anywhere
 * else. adsp_see=N and adsp_see_hid=N, given, replace it (0 turns it off). board/adsp.c and board/imu.c both ask, so that they agree.
 */
uint32_t hakios_adsp_see_default(void);

/* The run's end: nothing more is given to Darwin (the hw.sensors.* flags go back to 0). Said once. */
void hakios_motion_close(void);

/*
 * The sensors whose sequence numbers hw.sensors.wait (drivers/board/imu.c) lets backboardd's threads block on. The numbers
 * are the same in userland/userland/src/hid_orientation.h (HAKIOS_SENSE_*): change both together.
 */
enum hakios_sense {
	HAKIOS_SENSE_ORIENTATION,
	HAKIOS_SENSE_MOTION,
	HAKIOS_SENSE_GYRO,
	HAKIOS_SENSE_PROX,
	HAKIOS_SENSE_MAG,
	HAKIOS_SENSE_COUNT,
};

/* One sample of SENSOR was put out (or it changed): the number goes up and whoever waits for it is woken. Never from an interrupt. */
void hakios_sense_bump(enum hakios_sense sensor);

/* A subscription or enable state changed: every sensor's number goes up, so the waiting threads look again. */
void hakios_sense_kick(void);

#endif /* _SYS_BOARD_MOTION_H */
