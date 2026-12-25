/*
 * rwtouch: replay touches through /dev/hakios-touch (see board/input.h).
 *
 * usage: rwtouch STEP...
 *   wait SECONDS                 pause
 *   tap X Y                      a short touch
 *   swipe X0 Y0 X1 Y1 [MS]       drag from one point to the other in MS milliseconds (default 300)
 *   drag X0 Y0 X1 Y1 MS HOLD [GRAB]
 *                                the same, then stay at the end HOLD milliseconds before letting go
 *                                (what is dragged is held where it was taken, neither flung nor sprung back);
 *                                GRAB milliseconds of staying still first, for what has to be picked up
 *                                before it will move -- an icon of the home screen wants about 700
 *   flick X0 Y0 X1 Y1 MS         as a finger flicks: from rest, faster and faster (the way t squared grows), and
 *                                let go on the move at the end -- swipe and drag stay still a sample's time before
 *                                letting go, which UIKit reads as a drag that stopped, not a fling
 *   hold X Y MS                  touch and stay
 *   zigzag X Y0 Y1 MS N [STEP]   touch at Y0, go to Y1 in MS milliseconds and back again, N times, then let go;
 *                                a sample every STEP milliseconds (default 8, what the touch screen gives, as
 *                                swipe and drag give them):
 *                                for measuring how far behind the finger the screen is (tools/latency.py)
 *   button NAME [MS]             press a button: home, lock, volup, voldown
 *   read                         print the samples that arrive, forever (to watch the queue)
 *   notify NAME                  post a Darwin notification (com.hakios.unlock: see inject_sb.c)
 *   bench                        the scripted UI workload of boot-arg ui_bench=N (nothing without it): see bench() below
 *   clock                        how long short sleeps really take (a check of the kernel's timers)
 * Positions are fractions of the screen: 0 0 is the top left corner, 1 1 the bottom right.
 * Example, "swipe up from the bottom edge two minutes after boot":
 *   rwtouch wait 120 swipe 0.5 0.99 0.5 0.4 250
 */
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <sys/qos.h>
#include <sys/sysctl.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "board/input.h"

static int device;

static void
post(uint32_t type, double x, double y)
{
	struct hakios_touch t = { .type = type, .finger = 0, .x = (uint32_t)(x * 65535.0 + 0.5), .y = (uint32_t)(y * 65535.0 + 0.5) };

	if (write(device, &t, sizeof(t)) != (ssize_t)sizeof(t)) {
		perror("rwtouch: write");
		exit(1);
	}
}

static void
button(uint32_t which, int ms)
{
	struct hakios_touch t = { .type = HAKIOS_BUTTON_DOWN, .finger = which };

	if (write(device, &t, sizeof(t)) != (ssize_t)sizeof(t)) {
		perror("rwtouch: write");
		exit(1);
	}
	usleep((useconds_t)ms * 1000);
	t.type = HAKIOS_BUTTON_UP;
	write(device, &t, sizeof(t));
}

#define SAMPLE_MS       8               /* a sample every so many milliseconds: what the touch screen gives */

static mach_timebase_info_data_t timebase;

/* Until `at` microseconds after `start` (mach_absolute_time()): on a clock of its own, not one sleep after another */
static void
sleep_until(uint64_t start, uint64_t at)
{
	uint64_t now_us;

	do {
		now_us = (mach_absolute_time() - start) * timebase.numer / timebase.denom / 1000;
		if (now_us < at) {
			usleep((useconds_t)(at - now_us));
		}
	} while (now_us < at);
}

/*
 * A sample every SAMPLE_MS on the way, each where the finger would be by then. (Once one sleep of a
 * frame after another: those came out at 21 ms apart, 48 samples a second, fewer than the display's
 * 60 frames, and an application that is moved by the samples drew no more frames than that.)
 */
static void
flick(double x0, double y0, double x1, double y1, int ms)
{
	uint64_t start, total_us = (uint64_t)(ms > 0 ? ms : 1) * 1000;

	post(HAKIOS_TOUCH_DOWN, x0, y0);
	start = mach_absolute_time();
	for (uint64_t at = SAMPLE_MS * 1000;; at += SAMPLE_MS * 1000) {
		double part;

		if (at > total_us) {
			at = total_us;
		}
		part = (double)at / (double)total_us;
		part *= part;
		sleep_until(start, at);
		post(HAKIOS_TOUCH_MOVE, x0 + (x1 - x0) * part, y0 + (y1 - y0) * part);
		if (at == total_us) {
			break;
		}
	}
	/* (off the glass where the next sample would have been, at the speed it had: still moving) */
	{
		const double ahead = 2.0 * SAMPLE_MS * 1000 / (double)total_us;
		double ux = x1 + (x1 - x0) * ahead, uy = y1 + (y1 - y0) * ahead;

		ux = ux < 0 ? 0 : ux > 1 ? 1 : ux;
		uy = uy < 0 ? 0 : uy > 1 ? 1 : uy;
		sleep_until(start, total_us + SAMPLE_MS * 1000);
		post(HAKIOS_TOUCH_UP, ux, uy);
	}
}

static void
drag(double x0, double y0, double x1, double y1, int ms, int hold, int grab)
{
	uint64_t start, total_us = (uint64_t)(ms > 0 ? ms : 1) * 1000;

	post(HAKIOS_TOUCH_DOWN, x0, y0);
	/*
	 * grab: stay where the finger landed before moving at all. An icon of the home screen is
	 * picked up by a long press and only then dragged, and it has to be one touch throughout --
	 * a press that ends puts up the icon's menu instead.
	 */
	for (int waited = 0; waited < grab; waited += 100) {
		usleep(100000);
		post(HAKIOS_TOUCH_MOVE, x0, y0);
	}
	start = mach_absolute_time();
	for (uint64_t at = SAMPLE_MS * 1000;; at += SAMPLE_MS * 1000) {
		double part;

		if (at > total_us) {
			at = total_us;
		}
		part = (double)at / (double)total_us;
		sleep_until(start, at);
		post(HAKIOS_TOUCH_MOVE, x0 + (x1 - x0) * part, y0 + (y1 - y0) * part);
		if (at == total_us) {
			break;
		}
	}
	usleep(16000);
	if (hold > 0) {
		/* (a sample now and then, as a finger that stays still still gives) */
		for (int waited = 0; waited < hold; waited += 100) {
			usleep(100000);
			post(HAKIOS_TOUCH_MOVE, x1, y1);
		}
	}
	post(HAKIOS_TOUCH_UP, x1, y1);
}

static void
zigzag(double x, double y0, double y1, int ms, int times, int step_ms)
{
	uint64_t start, legs = (uint64_t)times * 2, total_us = legs * (uint64_t)ms * 1000;

	post(HAKIOS_TOUCH_DOWN, x, y0);
	start = mach_absolute_time();
	for (uint64_t at = (uint64_t)step_ms * 1000; at <= total_us; at += (uint64_t)step_ms * 1000) {
		uint64_t leg = at / ((uint64_t)ms * 1000), within = at % ((uint64_t)ms * 1000);
		double part = (double)within / (ms * 1000.0), y;

		if (leg >= legs) {
			leg = legs - 1;
			part = 1;
		}
		y = leg % 2 == 0 ? y0 + (y1 - y0) * part : y1 + (y0 - y1) * part;
		sleep_until(start, at);
		post(HAKIOS_TOUCH_MOVE, x, y);
	}
	usleep(16000);
	post(HAKIOS_TOUCH_UP, x, y0);
}

/*
 * boot-arg ui_bench=N: the same sequence N times through the queue the touch screen uses, from a fixed time after
 * boot, between the notifications com.hakios.ui_bench.start and .end that the Metal plug-in's frame pacing keys on
 * ("frame pacing (ui_bench window)"). Every step logs "ui_bench: step K: WHAT at uptime S kernel T": S is CLOCK_MONOTONIC
 * (the clock of the plug-in's lines), T is mach_absolute_time() in seconds (the clock of the kernel's "freeze" and "tl:"
 * lines). Positions are for the default home screen layout of the 1080x2340 panel; no step
 * taps anywhere but the Settings icon, so nothing is changed: the rest is swipes, and the home button.
 *   ui_bench_at=S (default 90): uptime of the unlock swipe; the sequence starts 30 s later.
 */
static double
uptime(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int bench_step;
static int bench_step_token = -1;

/* the step number is also the state of the notification com.hakios.ui_bench.step, which the Metal plug-in in backboardd reads to
 * tell the steps' frames apart ("ui_bench step N:" lines): set before the post, so a reader woken by it sees this number */
static void
mark(const char *what)
{
	double at = uptime();
	uint64_t kernel = mach_absolute_time();

	printf("ui_bench: step %d: %s at uptime %.3f kernel %.3f\n", ++bench_step, what, at,
	    (double)kernel * timebase.numer / timebase.denom / 1e9);
	fflush(stdout);
	if (bench_step_token >= 0) {
		notify_set_state(bench_step_token, (uint64_t)bench_step);
		notify_post("com.hakios.ui_bench.step");
	}
}

/* Round 2 of ui_bench=2 recorded no frame for the Settings scroll (steps 49-58 of every log, e.g. 154252): the tap
 * reopens the Preferences left suspended by round 1, SpringBoard shows it Visible, but the drags reach it as no
 * work at all (Preferences 0 ms of CPU, no frame, 1 s pauses), while round 1 starts it with an exec and works.
 * So each round after the first starts from a cold Preferences: it is killed after the home swipe.
 * ub_warm=1: leave it running (the old bench). */
static int
bench_procs(const char *name, int kill_them)
{
	int found = 0;

	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *procs;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || size == 0 || (procs = malloc(size * 2)) == NULL) {
		return 0;
	}
	size *= 2;
	if (sysctl(mib, 3, procs, &size, NULL, 0) == 0) {
		for (size_t i = 0; i < size / sizeof(procs[0]); i++) {
			if (strcmp(procs[i].kp_proc.p_comm, name) == 0) {
				if (kill_them) {
					printf("ui_bench: killing %s (pid %d) for a cold start\n", name, procs[i].kp_proc.p_pid);
					kill(procs[i].kp_proc.p_pid, SIGKILL);
				}
				found++;
			}
		}
	}
	free(procs);
	fflush(stdout);
	return found;
}

static int
bench_kill(const char *name)
{
	return bench_procs(name, 1);
}

static void
bench(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;
	int rounds, start = 90, warm;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (at = strstr(args, "ui_bench=")) == NULL ||
	    (rounds = atoi(at + 9)) <= 0) {
		return;
	}
	if ((at = strstr(args, "ui_bench_at=")) != NULL && atoi(at + 12) > 0) {
		start = atoi(at + 12);
	}
	warm = strstr(args, "ub_warm=1") != NULL;
	printf("ui_bench: %d rounds, unlock at uptime %d s\n", rounds, start);
	if (notify_register_check("com.hakios.ui_bench.step", &bench_step_token) != NOTIFY_STATUS_OK) {
		bench_step_token = -1;
		printf("ui_bench: no step number for the plug-in (notify_register_check failed)\n");
	}
	while (uptime() < start) {
		usleep(500000);
	}
	mark("unlock (swipe up from the bottom edge)");
	drag(0.5, 0.985, 0.5, 0.3, 250, 0, 0);
	usleep(3000000);
	mark("tap where a first boot's alert has Don't Allow (nothing on the home screen)");
	post(HAKIOS_TOUCH_DOWN, 0.27, 0.582);
	usleep(60000);
	post(HAKIOS_TOUCH_UP, 0.27, 0.582);
	/* The unlock swipe is lost when the start is busy (logs/132804..135909): the swipes of round 1 then opened Today View on
	 * the lock screen, and the tap on Settings hit its Tips widget. So it is made again. With an app left open by an earlier
	 * boot (Safari, after a video test) that swipe opens the app switcher: HOME then leads to the home screen. */
	usleep(8000000);
	drag(0.5, 0.985, 0.5, 0.3, 250, 0, 0);
	usleep(3000000);
	button(HAKIOS_BUTTON_HOME, 100);
	usleep(3000000);
	button(HAKIOS_BUTTON_HOME, 100);
	usleep(15500000);
	notify_post("com.hakios.ui_bench.start");
	mark("window start");
	for (int r = 1; r <= rounds; r++) {
		printf("ui_bench: round %d of %d\n", r, rounds);
		for (int k = 0; k < 10; k++) {
			mark(k % 2 == 0 ? "home page swipe left" : "home page swipe right");
			if (k % 2 == 0) {
				drag(0.85, 0.5, 0.15, 0.5, 250, 0, 0);
			} else {
				drag(0.15, 0.5, 0.85, 0.5, 250, 0, 0);
			}
			usleep(1000000);
		}
		for (int k = 0; k < 3; k++) {
			mark("Control Center down (top right corner)");
			drag(0.92, 0.003, 0.92, 0.5, 250, 0, 0);
			usleep(2000000);
			mark("Control Center dismissed (home button)");
			button(HAKIOS_BUTTON_HOME, 80);
			usleep(2000000);
		}
		/* (the Weather and Calendar widgets on the first page moved Settings to the fourth row, first; the
		 * old place, third row second, is Games now, and the drags after it pulled down Spotlight's search) */
		/* (a tap 2 s after the home button that closed Control Center was lost once, run 220051: a second more
		 * for SpringBoard to settle, and a press of 100 ms) */
		/* a lost page swipe leaves the second page up, where the tap opened VoiceMemos (runs 124247..144724): HOME goes
		 * to the first page, and does nothing there */
		button(HAKIOS_BUTTON_HOME, 80);
		usleep(1000000);
		mark("open Settings (tap its icon: fourth row, first)");
		post(HAKIOS_TOUCH_DOWN, 0.16, 0.685);
		usleep(100000);
		post(HAKIOS_TOUCH_UP, 0.16, 0.685);
		usleep(4000000);
		/* round 1's tap can land before the first page's widgets have moved Settings to that place: Maps is
		 * there then (every v8 boot, logs/142656..232017), and the round measured a map instead of Settings */
		for (int t = 0; t < 2 && bench_kill("Maps") > 0; t++) {
			printf("ui_bench: the tap opened Maps, not Settings: tapped again\n");
			button(HAKIOS_BUTTON_HOME, 100);
			usleep(2000000);
			post(HAKIOS_TOUCH_DOWN, 0.16, 0.685);
			usleep(100000);
			post(HAKIOS_TOUCH_UP, 0.16, 0.685);
			usleep(4000000);
		}
		if (bench_procs("Preferences", 0) == 0) {
			printf("ui_bench: WARN round %d: Settings did not open, this run does not count\n", r);
			fflush(stdout);
		}
		for (int k = 0; k < 5; k++) {
			mark("Settings list scrolled down");
			drag(0.5, 0.8, 0.5, 0.3, 250, 0, 0);
			usleep(1000000);
			mark("Settings list scrolled up");
			drag(0.5, 0.3, 0.5, 0.8, 250, 0, 0);
			usleep(1000000);
		}
		mark("home (swipe up from the bottom edge)");
		drag(0.5, 0.995, 0.5, 0.4, 250, 0, 0);
		usleep(3000000);
		if (r < rounds && !warm) {
			bench_kill("Preferences");
			usleep(2000000);
		}
	}
	mark("window end");
	notify_post("com.hakios.ui_bench.end");
	printf("ui_bench: done, %d steps\n", bench_step);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	/* a gesture is a matter of timing: do not let the rest of a busy system stretch it */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	mach_timebase_info(&timebase);
	device = open(HAKIOS_TOUCH_DEVICE, O_RDWR);
	if (device < 0) {
		perror("rwtouch: " HAKIOS_TOUCH_DEVICE);
		return 1;
	}
	for (int i = 1; i < argc; i++) {
		const char *step = argv[i];
		int left = argc - i - 1;

		if (strcmp(step, "wait") == 0 && left >= 1) {
			usleep((useconds_t)(atof(argv[i + 1]) * 1e6));
			i += 1;
		} else if (strcmp(step, "tap") == 0 && left >= 2) {
			double x = atof(argv[i + 1]), y = atof(argv[i + 2]);

			post(HAKIOS_TOUCH_DOWN, x, y);
			usleep(60000);
			post(HAKIOS_TOUCH_UP, x, y);
			i += 2;
		} else if (strcmp(step, "zigzag") == 0 && left >= 5) {
			int step_ms = left >= 6 && atoi(argv[i + 6]) > 0 ? atoi(argv[i + 6]) : 8;

			zigzag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atoi(argv[i + 4]), atoi(argv[i + 5]), step_ms);
			i += left >= 6 && atoi(argv[i + 6]) > 0 ? 6 : 5;
		} else if (strcmp(step, "hold") == 0 && left >= 3) {
			double x = atof(argv[i + 1]), y = atof(argv[i + 2]);

			post(HAKIOS_TOUCH_DOWN, x, y);
			usleep((useconds_t)atoi(argv[i + 3]) * 1000);
			post(HAKIOS_TOUCH_UP, x, y);
			i += 3;
		} else if (strcmp(step, "button") == 0 && left >= 1) {
			const char *name = argv[i + 1];
			uint32_t which = strcmp(name, "home") == 0 ? HAKIOS_BUTTON_HOME : strcmp(name, "lock") == 0 ?
			    HAKIOS_BUTTON_LOCK : strcmp(name, "volup") == 0 ? HAKIOS_BUTTON_VOLUME_UP :
			    strcmp(name, "voldown") == 0 ? HAKIOS_BUTTON_VOLUME_DOWN : 0;
			int ms = left >= 2 && argv[i + 2][0] >= '0' && argv[i + 2][0] <= '9' ? atoi(argv[i + 2]) : 0;

			if (which == 0) {
				fprintf(stderr, "rwtouch: buttons are home, lock, volup and voldown\n");
				return 2;
			}
			button(which, ms ? ms : 80);
			i += ms ? 2 : 1;
		} else if (strcmp(step, "swipe") == 0 && left >= 4) {
			int ms = left >= 5 && argv[i + 5][0] >= '0' && argv[i + 5][0] <= '9' ? atoi(argv[i + 5]) : 0;

			drag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), ms ? ms : 300, 0, 0);
			i += ms ? 5 : 4;
		} else if (strcmp(step, "flick") == 0 && left >= 5) {
			flick(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), atoi(argv[i + 5]));
			i += 5;
		} else if (strcmp(step, "drag") == 0 && left >= 6) {
			int grab = left >= 7 && argv[i + 7][0] >= '0' && argv[i + 7][0] <= '9' ? atoi(argv[i + 7]) : 0;

			drag(atof(argv[i + 1]), atof(argv[i + 2]), atof(argv[i + 3]), atof(argv[i + 4]), atoi(argv[i + 5]),
			    atoi(argv[i + 6]), grab);
			i += grab ? 7 : 6;
		} else if (strcmp(step, "notify") == 0 && left >= 1) {
			uint32_t status = notify_post(argv[i + 1]);

			printf("rwtouch: notification %s: %s\n", argv[i + 1], status == NOTIFY_STATUS_OK ? "posted" : "FAILED");
			i += 1;
		} else if (strcmp(step, "bench") == 0) {
			bench();
		} else if (strcmp(step, "clock") == 0) {
			static const useconds_t lengths[] = { 1000, 16000, 100000 };
			mach_timebase_info_data_t timebase;

			mach_timebase_info(&timebase);
			for (unsigned k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
				uint64_t start = mach_absolute_time(), worst = 0, total;

				for (int n = 0; n < 20; n++) {
					uint64_t before = mach_absolute_time(), took;

					usleep(lengths[k]);
					took = mach_absolute_time() - before;
					worst = took > worst ? took : worst;
				}
				total = (mach_absolute_time() - start) * timebase.numer / timebase.denom / 1000;
				printf("rwtouch: 20 sleeps of %u us took %llu us (the longest %llu us)\n", lengths[k],
				    (unsigned long long)total, (unsigned long long)(worst * timebase.numer / timebase.denom / 1000));
			}
		} else if (strcmp(step, "read") == 0) {
			struct hakios_touch t;

			while (read(device, &t, sizeof(t)) == (ssize_t)sizeof(t)) {
				if (t.type >= HAKIOS_BUTTON_DOWN) {
					printf("rwtouch: button %u %s\n", t.finger, t.type == HAKIOS_BUTTON_DOWN ? "down" : "up");
					continue;
				}
				printf("rwtouch: %s finger %u at %.3f %.3f\n", t.type == HAKIOS_TOUCH_DOWN ? "down" :
				    t.type == HAKIOS_TOUCH_MOVE ? "move" : "up  ", t.finger, t.x / 65535.0, t.y / 65535.0);
			}
			return 0;
		} else {
			fprintf(stderr, "rwtouch: bad step \"%s\"\n", step);
			return 2;
		}
		usleep(50000);
	}
	return 0;
}
