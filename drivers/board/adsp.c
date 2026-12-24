/*
 * The audio DSP, started, and spoken to: step 1 of sound. Its memory and its firmware's directory
 * are the board's adsp { }, the way to it the SoC file's ipc { } and rpmh { }; nothing here is touched
 * unless a boot-arg asks for it.
 *
 * The SoC's audio (LPASS: its clocks, its I2S and SoundWire, the codec's macros) does not belong
 * to the application processor. It is the audio DSP's -- a Hexagon of its own inside LPASS,
 * Android's "adsp" -- which stays in reset until somebody loads it, exactly as the Wi-Fi's does
 * (board/wifi.c): the phone's own signed image, adsp.mdt and adsp.b02 to adsp.b36 from
 * /vendor/firmware_mnt/image of its Android (20 MB: in the system image under /fw, or with ADSP=1 in
 * the small one, see image_file()), goes into the 64 MB reserved for it, TrustZone is
 * asked to authenticate and start it, and from there everything is conversation through the
 * shared memory: SMP2P for "up", "given up", "stopped"; GLINK for channels; QRTR on the channel
 * "IPCRTR" for the services the DSP offers. (Reading an LPASS clock register from here ends the
 * kernel with an external abort: the DSP owns that block, and talks about it only this way.)
 * What audio needs of it later -- the audio services, the codec, the speaker's path -- is for the
 * steps after this one; this file only brings the DSP up and the link with it.
 *
 * The way is the Wi-Fi DSP's, taken over from board/wifi.c with the audio DSP's numbers: its
 * comments say why each thing is done so. What is different is said here:
 *   - processor 2 (not 13) in the shared memory; its SMP2P items 443 (its) and 429 (ours), its
 *     last words in item 423; GLINK's three items in our partition with it
 *   - its doorbells are IPCC client 3 (LPASS): signal 0 GLINK, signal 2 SMP2P
 *   - TrustZone knows it as image 1; its memory is the board's (adsp { } memory and memory_size; dt:
 *     the reserved memory the DSP's node points at), every byte of which the image may take
 *   - the always-on processor is told of it as "adsp"
 *   - the Wi-Fi DSP may be running at the same time (wifi=1): the mailbox to the always-on
 *     processor and the lock for allocating in the shared memory are the two things both use,
 *     each behind a lock both take (board/wifi.c); the doorbells are only counted here, and
 *     only the audio DSP's are cleared from here
 * The code is a copy, not a shared library, for now: step 1 is not to change what the Wi-Fi does.
 *
 * Boot-arg adsp_step=N performs steps 1 to N and stops; as with wifi_step, a step says what it is
 * about to touch before it touches it, and a step that does not find what it needs ends the
 * sequence. adsp=1 is all of them, on a thread beside the system's start (the davinci's default, with adsp_sensors=1 and
 * adsp_fastrpc=4: adsp=0 turns it off).
 *
 *   1  reads   the shared memory: our partition with the DSP, its items, whether it has run
 *              since the phone was started (its SMP2P item is there if so), its last words
 *   2  reads   the firmware in the small image: is it whole, does it fit the reserved memory
 *   3  writes  the always-on processor's mailbox open, unless it is (the Wi-Fi may have opened it)
 *   4  asks    TrustZone to take the image's header (image 1) and where the image will be; a
 *              DSP that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the DSP's memory, and reads it back
 *   6  writes  our SMP2P item (429) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the DSP's rails, writes "adsp: on" to the always-on processor, asks
 *              TrustZone to authenticate and start the DSP, and watches for its first words
 *              (answering in our item what SMP2P has us answer)
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channel "IPCRTR" opened both ways, our intents;
 *              from here a thread of ours listens to the DSP
 *  10  talks   QRTR on that channel: hello both ways, and the services the DSP tells of, written
 *              down for adsp_listen seconds (default 3)
 *  11  talks   APR, on the channel apr_audio_svc that the DSP opens and we answer as well: whether
 *              the audio services are up, and which there are (see step_apr())
 *
 * Once everything is up with adsp=1, the sound's path takes over (board/sound.c, boot-arg sound=N):
 * hakios_adsp_apr() is how it speaks to the audio services (any service, port and token; what
 * nobody waits for goes to its handler of events), and it is stopped before the DSP is.
 *
 * What is started is stopped: when the steps are over (unless adsp_keep=1, and then when the run
 * ends), and on a panic's way back to the loader. The DSP is asked first (bit 0 of our entry
 * "master-kernel"), then TrustZone shuts it down, then the always-on processor hears "adsp: off".
 * A DSP that a kernel before this one left running is found by its item and treated the same way
 * before this one is started; one that was shut down without having said it stopped is not
 * started again unless adsp_again=1 (the Wi-Fi DSP reset the phone, twice, when that was tried).
 *
 * More boot-args: adsp_new=K (steps K on have not been seen to work, and wait adsp_pause=MS after
 * each announcement, default 2200: what the loader needs to note the end of the log), adsp_wait=S
 * (how long step 7 watches for "up", default 10), adsp_keep=1, adsp_again=1, adsp_return=1 (back
 * to the loader when the steps are over).
 *
 * An SM7150 (the Mi 9T; board feature "adsp-sm7150", no adsp { } or ipc { } section needed) is the same driver with that
 * chip's numbers (chip_sm7150()): the DSP is rung through APCS bits (no IPCC), the TrustZone calls are made between the
 * crypto engine's bandwidth votes (board/sm7150_rpmh.c, as the modem's are), the rails, the mailbox to the always-on
 * processor and a missing battery manager do not end the sequence, and adsp_no_shutdown=1 leaves TrustZone's slow
 * shutdown call out (the modem's driver saw it never answer on this chip, seconds after the start). Its firmware is
 * fw/adsp.mdt and fw/adsp.b00..b26 (the phone's /vendor/firmware_mnt/image, 18 MB) in the small image or on the root.
 *
 * Nothing here writes a clock or changes a pin. One request goes to RPMh, as Linux makes it: the
 * DSP's two rails, LCX and LMX, at level 384 while it boots, given back when it says it has asked
 * for its own (see rails()).
 *
 * Addresses are from the phone's own device tree (qcom,lpass@3700000, qcom,smp2p-adsp,
 * qcom,glink/adsp, qcom,ipcc@408000, power-controller@c300000, reserved-memory), layouts from
 * Linux (see board/wifi.c for the files).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/uio_internal.h>
#include <sys/board/input.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/motion.h>
#include "kernel.h"
#include "scm.h"
#include "cache.h"
#include "board.h"
#include "time.h"

/* What the Wi-Fi's DSP and this one both use (board/wifi.c). */
extern lck_mtx_t hakios_aop_mailbox_lock;
extern lck_mtx_t hakios_smem_alloc_lock;

static LCK_GRP_DECLARE(adsp_lock_group, "hakios-adsp");

#define STEPS                   11

static uint32_t last_step, pause_ms = 2200, listen_seconds = 3;
static uint32_t step;                   /* the one being performed */
static uint32_t new_from;               /* the first of the steps that have not been seen to work: they wait */
static char last_write[96] = "nothing written";
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */

/*
 * Every line goes to the log the loader reads from another core as well (as in board/wifi.c);
 * with adsp=1 only the few that say how it went (tell()), the rest to the kernel's own log.
 */

static LCK_MTX_DECLARE(say_lock, &adsp_lock_group);
static bool quiet;

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	if (!quiet || aloud) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

/*
 * Text the DSP writes (its last words, the names of its entries and of the channels it opens), made fit
 * for the log, as board/wifi.c makes the Wi-Fi DSP's: at most `size` bytes of `from`, up to a zero, into
 * `to`, every byte that is not printable ASCII (0x20 to 0x7e) a '?', so that none of it moves the
 * console's cursor, colours it or begins a line of its own in the log the loader shows. `to` may be
 * `from`. Returns `to`.
 */
static char *
printable(char *to, size_t to_size, const void *from, size_t size)
{
	const uint8_t *in = from;
	size_t n;

	if (to_size == 0) {
		return to;
	}
	for (n = 0; n < size && n < to_size - 1 && in[n] != 0; n++) {
		to[n] = in[n] >= 0x20 && in[n] <= 0x7e ? (char)in[n] : '?';
	}
	to[n] = 0;
	return to;
}

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

/*
 * What the DSP's sensor domain waits for (logs/173835-run.log, logs/175733-run.log): the audio DSP of the SM7150 also runs the
 * sensors, in a protection domain of its own ("sensor_process"), and that domain has a start-up timer of 40 s
 * ("dog_virtual_user.c") that only its last initialisation group stops. With nothing of the phone's side behind it the
 * group never ends, the timer bites, and because this image cannot restart a single domain (num_pdr_records is 0) the whole
 * DSP goes fatal, 40 s after it started: audio dies with it. On Android the DSP's neighbours are there: the channels
 * "glink_ssr" and "fastrpcglink-apps-dsp" answered, QRTR services of the phone's side (the locator of protection domains,
 * the file transfer of the remote file system), two more SMP2P entries. The boot-args below give it each, one by one, so that
 * a run can tell which of them the domain was waiting for; the boot-arg adsp_sensors turns on all of them at once.
 *
 *   adsp_sensors=1  all of the next four (the first thing to try)
 *   adsp_chan=1     answer the DSP's channels "glink_ssr" and "fastrpcglink-apps-dsp" (what comes in on them is written to the
 *                   log and let go of)
 *   adsp_qmi=1      be a QRTR node with a service: the protection-domain locator (QMI service 0x40, instance 1), answered
 *                   with an empty database; every request its clients make is written to the log
 *   adsp_tftp=1     the remote file system's TFTP service (4096; instance adsp_tftp_instance=N, default 0): every
 *                   read is answered "file not found", every write taken and let go of
 *   adsp_smp2p=1    two more entries in our SMP2P item, "sleepstate" and "rdbg", as Android's device tree has
 *   adsp_fastrpc=N  be the host of the DSP's FastRPC, on the channel "fastrpcglink-apps-dsp" (the channels are answered by it
 *                   alone, but not the locator and the file service: those come with the sensors' boot-arg above): the sensor
 *                   domain's init is thought to wait for its client on our side, which on Android is sscrpcd (the sensors'
 *                   daemon). N is how far this goes, so that one run each can tell which step the domain needs: 1 attach to
 *                   the sensor domain (the call sscrpcd's FASTRPC_INIT_ATTACH_SENSORS makes, one invoke of the process-group
 *                   handle with our process id); 2 ... and the listener's init2 (handle 3; its old init only if init2
 *                   fails, as Android's libadsprpc); 3 ... and the listener's next2 loop, every request the DSP makes of the phone's side (its apps_remotectl and apps_std: files, the
 *                   registry) written to the log and answered with an error; 4 ... and what the DSP's sensor domain needs of the
 *                   phone's side to go on: before init2 the DEFAULT LISTENER is registered (remotectl, handle 0, opens
 *                   "adsp_default_listener", then its method 0: what sscrpcd does, and without it every file the DSP wants
 *                   waits for ever), and in the next2 loop the requests are served: remotectl open and close of "apps_std", and
 *                   apps_std's stat, fileExists, fopen, fread, fseek, ftell, flen, fclose, opendir, readdir and closedir, on files read
 *                   only from the image's /hakios/dsp (/vendor, /mnt/vendor/persist and /persist, /sys of the DSP's paths; any
 *                   other path is not there; every write is refused). The messages go in memory of ours that the DSP
 *                   reaches through the audio context of the SMMU, on the stream Android's adsprpc has (0x1b23); with that log on
 *                   every message both ways is in the log (the errors are, the first 5 of each kind)
 *   adsp_fastrpc_error=N  the answer to each request of the DSP's at level 3 (the error code as the DSP knows it; default 2, AEE_EFAILED)
 *   adsp_see=N      be a client of the DSP's sensors (the QMI service 400, "SNS_CLIENT", of the sensor domain: the sensors section of
 *                   this file, and board/sensors_see.h for the messages), 2 on the davinci (a board with "adsp-sm7150", while adsp is not 0:
 *                   sm7150_default()) and OFF elsewhere unless set; adsp_see=0 turns it off -- N is how far it goes: 1 asks the
 *                   SUID sensor for the SUID of every data type of adsp_see_types and writes them to the log (no sensor is
 *                   switched on), 2 ... and configures the sensors of adsp_see_stream (accel and gyro unless said otherwise) to
 *                   stream at adsp_see_rate, and write their first events, then statistics, to the log. Nothing is sent
 *                   to the iOS side unless adsp_see_hid (below) says so (it does, by default, where adsp_see is 2 by default), and no rail, pin or register of ours is touched: the
 *                   DSP's own drivers switch the chips on when a stream is configured, and the end of the run (or of the
 *                   link) tells it the client has gone
 *   adsp_see_rate=N      the sample rate of the streams, whole Hz, 1 to 400 (default 50)
 *   adsp_see_types=MASK  the data types looked up at level 1 (a bit each, from bit 0: accel gyro mag ambient_light proximity
 *                   device_orient gravity rotv game_rv geomag_rv ori pickup tilt sig_motion pedometer sensor_temperature mag_cal (bit 16) ambient_light_cal_strm (bit 17, Xiaomi's light stream, which the
 *                   plain ambient_light never answered on the davinci; its events count as light);
 *                   default 0x3ffff, all)
 *   adsp_see_stream=MASK the data types streamed at level 2 (the same bits; default 3, accel and gyro, plus the bits adsp_see_env says: 0x1f on the davinci, with mag, ambient_light and proximity -- those last two are started on change; always looked up too)
 *   see_trim=1           (default 1; 0 off) with adsp_see=2, do not start the calibrated magnetometer (mag_cal: 0 samples in the baseline run,
 *                   where nobody turned the phone and calibration events, id 1022, were not told apart; see_trim=0 starts it and says them;
 *                   logs/210956-run.log; the raw mag serves Darwin) and, of the two light streams, only ambient_light_cal_strm (both
 *                   reach hakios_als_report alike, see_env_sample() slots 3 and 17; the baseline had 3456 events from the calibrated
 *                   one, 34 from ambient_light): ambient_light is not started. Logs "adsp: see: see_trim=1: streams trimmed: ..."
 *   see_dark=N           (default 2; 0 off) with adsp_see=2, the sensor streams while the screen is dark (hakios_adsp_dark from the
 *                   backlight only sets a flag and kicks the link thread, which does the work): 1 stops them (DEL_CLIENT, as the run's end
 *                   does, without closing Darwin's motion state) and on wake looks the sensors up and configures them again; 2 sends the
 *                   stream configurations again with a batch period of see_dark_batch_ms and the normal ones on wake. Logs "adsp: see:
 *                   dark: streams stopped|batched", "adsp: see: lit: streams back (N SENT ...)" and "adsp: see: lit: events in the 5 s ..."
 *   see_dark_batch_ms=N  the batch period of see_dark=2, milliseconds, 100 to 60000 (default 5000)
 *   adsp_see_log=N       how many of each sensor's first events are written to the log in full (default 8)
 *   adsp_see_stats=N     how many one-second statistics lines of the streams are written to the log, at most (default 20)
 *   adsp_see_hid=N       give what the DSP's accelerometer and gyroscope say to Darwin (needs adsp_see=2 with accel, and gyro for
 *                   its rates, streamed): 2 where adsp_see is 2 by default (the davinci), OFF elsewhere unless set; adsp_see_hid=0
 *                   turns it off (the screen then does not rotate). The samples are turned onto an iPhone's axes and into g (a phone face up
 *                   on a table reads z = -1000 milli-g; board/sensors_see_hid.h has the whole conversion) and given to board/imu.c's
 *                   state: 1 the orientation, the samples and the rates through backboardd's HID services, 2 ... and the orientation
 *                   straight into backboardd's orientation manager (imu.c's head says why, and which sysctls). orientation_hid=0,
 *                   motion_hid=0 and gyro_hid=0 keep their meaning
 *   adsp_see_env=MASK    give the DSP's other sensors to the phone, a bit each (default 7 where adsp_see is 2 by default, the davinci;
 *                   0 elsewhere unless set): 1 the light sensor (ambient_light, on change) to the backlight (hakios_als_report, which
 *                   bl_auto=1 turns into the panel's level), 2 the proximity sensor (on change) to Darwin's HID as a proximity
 *                   service (hw.sensors.prox), 4 the magnetometer (streamed at most 20 Hz, put out every adsp_see_hid_ms) to Darwin's
 *                   HID as a compass service (hw.sensors.mag). Each also needs its adsp_see_stream bit (2 mag, 3 ambient_light,
 *                   4 proximity; the default adsp_see_stream is 3 plus the bits of this mask, so 0x1f). adsp_see_env=0 gives none
 *   adsp_see_als_hz=N    the rate the light sensor (the TCS3701) is asked to stream at (513), 1 to 50, default 5; 0 asks on change (514), which
 *                   that sensor never answered on the davinci (logs/134610-run.log: 514 sent, no event)
 *   adsp_see_mag_cal=N   1 (default): the magnetometer given to Darwin is the DSP's calibrated one ("mag_cal", from sns_mag_cal), the raw one
 *                   until that speaks; 0: the raw one only (it reads about 220 uT on the davinci: an offset, no Earth's field)
 *   adsp_see_mag_fit=N   1: the compass (userland/userland/src/hid_sensors.h) finds the magnetometer's offset by a sphere fit and gives
 *                   Darwin nothing until it locks (hw.sensors.mag_fit reads 1); 0 (default): the samples as they are. With see_trim=0
 *                   the raw and the calibrated magnetometer are both fitted, which mixes them: use see_trim=1 with it
 *   adsp_see_hid_ms=N    the least time between two samples put out for Darwin, in milliseconds, 20 to 1000 (default 100: 10 a
 *                   second, which is what backboardd's library takes); every sample, 50 a second, still feeds the orientation
 *   adsp_see_hid_flip=MASK  turn the sign of one of the accelerometer's axes back, a bit each (1 x, 2 y, 4 z), if a tilt on the phone
 *                   shows the DSP's axes are not the phone's the way board/sensors_see_hid.h has them (default 0, none)
 *   adsp_restart=N  the fallback, when none of that is enough: a DSP that has given up is shut down and started again, up to N
 *                   times (100, say), the sound and the microphones started afresh with it: audio then works in
 *                   windows of about 40 s with a gap of some seconds
 */
static void fixes_read_see_hid(void);
static struct {
	bool chan, qmi, tftp, smp2p;
	uint32_t tftp_instance, restart, fastrpc, fastrpc_error;
	uint32_t see, see_rate, see_types, see_stream, see_log, see_stats;      /* the sensors' client (adsp_see) */
	uint32_t see_als_hz, see_mag_cal, see_mag_fit;                          /* the light sensor's rate (0: on change), the calibrated magnetometer wanted, the compass fit */
	uint32_t see_env;                                                       /* ... and the other sensors (adsp_see_env) */
	uint32_t see_dark, see_dark_batch_ms, see_trim;                         /* see_dark (0 off, 1 stop, 2 batch), its batch period, see_trim */
	uint32_t see_hid, see_hid_ms, see_hid_flip;                             /* ... and what Darwin is given of it (adsp_see_hid) */
} fix;

/*
 * The davinci's defaults (a board with "adsp-sm7150"; 2026-12-12, logs/210822-run.log and 211228-run.log): adsp=1, and with it
 * adsp_sensors=1 and adsp_fastrpc=4 -- without the default listener and the files the DSP's sensor domain never finishes its
 * start and the whole DSP is shut down 40 s later. adsp=0, adsp_sensors=0, adsp_fastrpc=0 turn each off.
 */
static bool
sm7150_default(void)
{
	uint32_t on = 1;

	if (!hakios_board_has(HAKIOS_HAS_ADSP_SM7150) || hakios_board_has(HAKIOS_HAS_ADSP)) {
		return false;
	}
	PE_parse_boot_argn("adsp", &on, sizeof(on));
	return on == 1;
}

/* board/motion.h: what adsp_see and adsp_see_hid are when the boot-args do not say (imu.c asks too) */
uint32_t
hakios_adsp_see_default(void)
{
	return sm7150_default() ? 2 : 0;
}

static void
fixes_read(void)
{
	uint32_t value = 0, all = sm7150_default() ? 1 : 0;

	PE_parse_boot_argn("adsp_sensors", &all, sizeof(all));
	fix.chan = fix.qmi = fix.tftp = fix.smp2p = all != 0;
	if (PE_parse_boot_argn("adsp_chan", &value, sizeof(value))) {
		fix.chan = value != 0;
	}
	if (PE_parse_boot_argn("adsp_qmi", &value, sizeof(value))) {
		fix.qmi = value != 0;
	}
	if (PE_parse_boot_argn("adsp_tftp", &value, sizeof(value))) {
		fix.tftp = value != 0;
	}
	if (PE_parse_boot_argn("adsp_smp2p", &value, sizeof(value))) {
		fix.smp2p = value != 0;
	}
	fix.fastrpc = sm7150_default() ? 4 : 0;
	PE_parse_boot_argn("adsp_fastrpc", &fix.fastrpc, sizeof(fix.fastrpc));
	if (fix.fastrpc > 4) {
		fix.fastrpc = 4;
	}
	fix.fastrpc_error = 2;
	PE_parse_boot_argn("adsp_fastrpc_error", &fix.fastrpc_error, sizeof(fix.fastrpc_error));
	if (fix.fastrpc != 0) {
		fix.chan = true;                /* (the channel has to be answered for the host's side of it) */
		hakios_audio_dsp_fastrpc_stream(true);
		printf("adsp: FastRPC at level %u: %s\n", fix.fastrpc, fix.fastrpc == 1 ? "attach to the sensor domain" : fix.fastrpc == 2 ?
		    "attach, and the listener's init2" : fix.fastrpc == 3 ? "attach, the listener's init2, and its next2 loop (every request "
		    "answered with an error)" : "attach, the default listener registered, init2, and the next2 loop serving the DSP's files "
		    "(read only, /hakios/dsp)");
	}
	fix.tftp_instance = 0;
	PE_parse_boot_argn("adsp_tftp_instance", &fix.tftp_instance, sizeof(fix.tftp_instance));
	fix.restart = 0;
	PE_parse_boot_argn("adsp_restart", &fix.restart, sizeof(fix.restart));
	fix.see = hakios_adsp_see_default();
	PE_parse_boot_argn("adsp_see", &fix.see, sizeof(fix.see));
	fix.see = fix.see > 2 ? 2 : fix.see;
	fix.see_rate = 50;
	PE_parse_boot_argn("adsp_see_rate", &fix.see_rate, sizeof(fix.see_rate));
	fix.see_types = 0x3ffff;
	PE_parse_boot_argn("adsp_see_types", &fix.see_types, sizeof(fix.see_types));
	fix.see_env = fix.see >= 2 ? 7 : 0;
	PE_parse_boot_argn("adsp_see_env", &fix.see_env, sizeof(fix.see_env));
	fix.see_env &= 7;
	fix.see_als_hz = 5;
	PE_parse_boot_argn("adsp_see_als_hz", &fix.see_als_hz, sizeof(fix.see_als_hz));
	fix.see_mag_cal = 1;
	PE_parse_boot_argn("adsp_see_mag_cal", &fix.see_mag_cal, sizeof(fix.see_mag_cal));
	fix.see_mag_fit = 0;
	PE_parse_boot_argn("adsp_see_mag_fit", &fix.see_mag_fit, sizeof(fix.see_mag_fit));
	fix.see_stream = 3 | ((fix.see_env & 1) ? 8 | (1u << 17) : 0) | ((fix.see_env & 2) ? 16 : 0) | ((fix.see_env & 4) ? 4 | (fix.see_mag_cal ? (1u << 16) : 0) : 0);
	PE_parse_boot_argn("adsp_see_stream", &fix.see_stream, sizeof(fix.see_stream));
	fix.see_trim = 1;                                       /* (default on: davinci 2026-12-13, light and brightness unchanged) */
	PE_parse_boot_argn("see_trim", &fix.see_trim, sizeof(fix.see_trim));
	if (fix.see_trim != 0 && fix.see >= 2) {
		/*
		 * Trimmed: the calibrated magnetometer (0 events in the baseline run: the raw one serves Darwin), and one of the two light
		 * streams. Both light streams reach the backlight alike (see_env_sample() gives slots 3 and 17 to env_als -> hakios_als_report),
		 * and the baseline run had 3456 events from ambient_light_cal_strm against 34 from ambient_light: the calibrated one stays,
		 * the other is dropped, but only if the calibrated one is asked for.
		 */
		uint32_t before = fix.see_stream;

		fix.see_stream &= ~(1u << 16);
		if ((fix.see_stream & (1u << 17)) != 0) {
			fix.see_stream &= ~8u;       /* (SEE_ALS) */
		}
		printf("adsp: see: see_trim=%u: streams trimmed: %s%s%s(streamed %#x -> %#x)\n", fix.see_trim,
		    (before & (1u << 16)) ? "mag_cal (0 events in the baseline), " : "",
		    (before & ~fix.see_stream & 8u) ? "ambient_light (ambient_light_cal_strm feeds the backlight), " : "",
		    before == fix.see_stream ? "none, " : "", before, fix.see_stream);
	}
	fix.see_dark = 2;                                       /* (default batch: every stream back on wake; mode 1 lost the light) */
	const bool dark_asked = PE_parse_boot_argn("see_dark", &fix.see_dark, sizeof(fix.see_dark));
	fix.see_dark = fix.see_dark > 2 ? 2 : fix.see_dark;
	fix.see_dark_batch_ms = 5000;
	PE_parse_boot_argn("see_dark_batch_ms", &fix.see_dark_batch_ms, sizeof(fix.see_dark_batch_ms));
	fix.see_dark_batch_ms = fix.see_dark_batch_ms < 100 ? 100 : fix.see_dark_batch_ms > 60000 ? 60000 : fix.see_dark_batch_ms;
	if (fix.see_dark != 0 && fix.see < 2) {
		if (dark_asked) {
			printf("adsp: see: see_dark=%u is not taken: it needs adsp_see=2\n", fix.see_dark);
		}
		fix.see_dark = 0;
	}
	if (fix.see_dark != 0) {
		printf("adsp: see: see_dark=%u: while the screen is dark the sensor streams are %s\n", fix.see_dark, fix.see_dark == 1 ?
		    "stopped (DEL_CLIENT) and looked up and configured again on wake" : "batched, and the normal configurations sent on wake");
	}
	fix.see_log = 8;
	PE_parse_boot_argn("adsp_see_log", &fix.see_log, sizeof(fix.see_log));
	fix.see_stats = 20;
	PE_parse_boot_argn("adsp_see_stats", &fix.see_stats, sizeof(fix.see_stats));
	if (fix.see != 0) {
		printf("adsp: the sensors' client is ON (adsp_see=%u): types looked up %#x, streamed %#x at %u Hz; its lines begin \"adsp: see:\"\n",
		    fix.see, fix.see_types, fix.see >= 2 ? fix.see_stream : 0, fix.see_rate);
	}
	fixes_read_see_hid();
	if (fix.chan || fix.qmi || fix.tftp || fix.smp2p || fix.restart || fix.fastrpc) {
		printf("adsp: for the sensors' domain: channels %s, locator %s, TFTP %s (instance %u), SMP2P entries %s; restarts allowed: %u\n",
		    fix.chan ? "ANSWERED" : "not", fix.qmi ? "OFFERED" : "not", fix.tftp ? "OFFERED" : "not", fix.tftp_instance,
		    fix.smp2p ? "ADDED" : "not", fix.restart);
	}
}

/* ---- register access (as in board/wifi.c) ------------------------------------------------------- */

#define HAKIOS_MMIO_EXACT
#include "mmio.h"

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("adsp: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("adsp: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("adsp: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the shared memory (board/wifi.c, step 1) --------------------------------------------------- */

static uint32_t smem_phys_v, smem_size_v;       /* the SoC file's ipc { } (an SM7150's: chip_sm7150()) */
#define SMEM_PHYS               ((unsigned long)smem_phys_v)
#define SMEM_SIZE               smem_size_v
#define SMEM_US                 0
#define SMEM_ADSP               2               /* dt: qcom,remote-pid of qcom,smp2p-adsp and qcom,glink/adsp */

#include "smem.h"                    /* the area's structures, its partitions and their items */

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-adsp, <443 429>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id of qcom,lpass@3700000).
 */
#define ITEM_SMP2P_OURS         429
#define ITEM_SMP2P_THEIRS       443
#define ITEM_CRASH_REASON       423

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	return hakios_smem_peek(&(struct hakios_smem){ smem, SMEM_SIZE }, offset, to, size);
}

/* The area for board/smem.h, mapped if it was not yet. */
static struct hakios_smem
smem_area(void)
{
	uint8_t first;

	(void)smem_peek(0, &first, sizeof(first));
	return (struct hakios_smem){ smem, SMEM_SIZE };
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_partition(&area, one, other, cacheline, size);
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_items(&area, partition, cacheline, found, max);
}

static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	struct hakios_smem area = smem_area();

	return hakios_smem_item(&area, SMEM_US, SMEM_ADSP, item, size);
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no partition for us and the audio DSP (0 and 2)\n", step);
		return;
	}
	count = smem_items(partition, cacheline, found, 256);
	printf("adsp: %u: the partition for us and the audio DSP (0 and 2): at %#lx, %#x bytes, of which %#x free; %u items\n", step,
	    SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("adsp: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

#include "smp2p.h"                   /* an SMP2P item's shape, and a word of it by name */

/* The bits of the DSP's entry "slave-kernel" (dt: the interrupts of qcom,lpass@3700000). */
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)

/* Our entry (dt: the child "master-kernel" of qcom,smp2p-adsp; "qcom,force-stop" of qcom,lpass@3700000). */
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)

static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at;
	uint32_t size = 0;

	if (at == 0) {
		at = smem_item(ITEM_SMP2P_THEIRS, &size);
		if (at == 0 || size < sizeof(*words)) {
			at = 0;
			return false;
		}
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		char name[sizeof(words->entry[i].name) + 1];

		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s = %#x;", printable(name, sizeof(name), words->entry[i].name,
		    sizeof(words->entry[i].name)), words->entry[i].value);
	}
	printf("adsp: %u: %s: SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

static void
show_crash_reason(void)
{
	char text[81];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		printf("adsp: %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	printable(text, sizeof(text), text, sizeof(text));
	if (text[0] == 0) {
		printf("adsp: %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		printf("adsp: %u: THE AUDIO DSP'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* ---- the doorbells, and the mailbox to the always-on processor (board/wifi.c, steps 2 and 7) ------ */

#include "ipc.h"                     /* the mailbox's words and the doorbells' registers */

static struct block aoss = { "mailbox", 0, 0x400 };              /* where: the SoC file's ipc { }, at the start */

#define IPCC_LPASS              3u              /* dt: mboxes of qcom,smp2p-adsp and qcom,glink/adsp */

static struct block ipcc = { "ipcc", 0, 0x1000 };                /* where: the SoC file's ipc { }, at the start */

/*
 * An SM7150 (the Mi 9T) has no IPCC. A processor is rung by writing a bit to the application processors' global mailbox,
 * APCS (dt: mailbox@17c00000, qcom,sm8150-apcs-hmss-global; its syscon at 0x17c0000c, which is APCS_IPC): the audio DSP's
 * for GLINK is the second cell of "mboxes" of qcom,glink/adsp (<&apcs_glb 0x18>: bit 24), its SMP2P the third cell of
 * "qcom,ipc" of qcom,smp2p-adsp (<&apcs 0 0x1a>: bit 26), the always-on processor's the "qcom,irq-mask" of
 * qcom,qmp-aop@c300000 (bit 0, as the modem's driver rings it). What the DSP rings back is a GIC interrupt (SPI 170 GLINK,
 * 172 SMP2P, 162 its watchdog) that nobody here enables: the shared memory is watched instead (as step 7 and the link's
 * thread do on every phone), so there is nothing to read, clear or enable.
 */
static bool sm7150;
static struct block apcs = { "apcs", 0x17c00000, 0x1000 };
#define APCS_IPC                0x0c
#define APCS_AOP                0
#define APCS_GLINK_ADSP         24
#define APCS_SMP2P_ADSP         26

static void
need_bells(void)
{
	need(sm7150 ? &apcs : &ipcc);
}

/* A signal to the audio DSP: IPCC_GLINK or IPCC_SMP2P. */
static void
ring_dsp(uint32_t signal)
{
	if (sm7150) {
		need(&apcs);
		wr(apcs.base + APCS_IPC, 1u << (signal == IPCC_GLINK ? APCS_GLINK_ADSP : APCS_SMP2P_ADSP));
		return;
	}
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_LPASS << 16 | signal);
}

static struct {
	uint32_t glink, smp2p, said;
	uint64_t since;
} doorbell;

/*
 * The audio DSP's rings, counted and cleared. Another's ring (the Wi-Fi DSP's, the always-on
 * processor's) is left for whoever listens for it: IPCC names the same one until it is cleared,
 * so the look ends there.
 */
static void
doorbells(void)
{
	if (sm7150) {
		return;                         /* (nothing to read: a ring is an interrupt nobody enables; the memory is looked at) */
	}
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != IPCC_LPASS) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("adsp: doorbell: +%llu.%03llu ms: signal %u of the audio DSP; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

static bool no_battmgr;                 /* an SM7150: this DSP has no battery manager to ask */
static uint32_t our_box;                /* where in the message memory our mailbox is; 0: not open */

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	if (sm7150) {
		need(&apcs);
		wr(apcs.base + APCS_IPC, 1u << APCS_AOP);
		return;
	}
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

/* Linux's qmp_open(), as board/wifi.c does it; what is done already is found done. Under the mailbox's lock. */
static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need_bells();
	if (get(&aoss, "magic", QMP_MAGIC) != QMP_MAGIC_VALUE || get(&aoss, "version", QMP_VERSION) != 1) {
		printf("adsp: %u: not a mailbox this knows\n", step);
		return false;
	}
	box = get(&aoss, "our mailbox", QMP_OUR_BOX);
	size = get(&aoss, "our mailbox's size", QMP_OUR_BOX_SIZE);
	if (!qmp_box_usable(box, size, aoss.size)) {
		printf("adsp: %u: our mailbox is not where a message fits\n", step);
		return false;
	}
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		printf("adsp: %u: the mailbox is open already (the Wi-Fi's start, or a kernel before this one, opened it)\n", step);
		our_box = box;
		return true;
	}
	put(&aoss, "their link, seen by us", QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	put(&aoss, "our link", QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n", step);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "their channel, seen by us", QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	printf("adsp: %u: THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN\n", step);
	our_box = box;
	return true;
}

/* A message to the always-on processor (Linux's qmp_send()), under the lock the Wi-Fi's start takes too. */
static bool
mailbox_send(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool sent = false;

	if (!leaving) {
		lck_mtx_lock(&hakios_aop_mailbox_lock);
	}
	if (our_box == 0 && (leaving || !mailbox_open())) {
		goto out;
	}
	strlcpy((char *)words, text, sizeof(words));
	printf("adsp: %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	if (rd(aoss.base + our_box) != 0) {
		printf("adsp: %u: our mailbox still holds a message of %u bytes: not sent\n", step, rd(aoss.base + our_box));
		goto out;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	if (!mailbox_wait(our_box, 0, 1000)) {
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second; it is taken back\n", step);
		wr(aoss.base + our_box, 0);
		goto out;
	}
	printf("adsp: %u: the always-on processor has taken it\n", step);
	sent = true;
out:
	if (!leaving) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
	}
	return sent;
}

/* ---- RPMh: the DSP's two rails, asked for while it boots ------------------------------------------------ */

/*
 * The audio DSP's logic and memories run from LPASS's own rails, LCX and LMX (dt: vdd_cx and
 * vdd_mx of qcom,lpass@3700000 are PM7325 L5 and L4 "level" regulators, RPMh resources lcx.lvl and
 * lmx.lvl), which the boot loader leaves at retention (16). Linux and Android ask for level 384
 * while the DSP boots, until it says it has asked for its own (bit 2, "proxy-unvote"); without it
 * the DSP rang once and left "SFR Init: wdog or kernel error suspected." in its last words.
 *
 * A request goes to RPMh through the application processor's sequencer (dt: rsc@18200000, DRV 2,
 * qcom,tcs-offset 0xd00, qcom,tcs-config: TCSs 0 and 1 are for requests made at once), as Linux's
 * rpmh-rsc.c writes one: the command's message id, address and value into a TCS that is idle, the
 * command enabled and marked to be waited for, the TCS put in "active" mode and triggered, and its
 * bit in the status of completions looked for. A rail asked for by level is asked by position in
 * the list of its levels that the boot loader's command database keeps (cmd-db.c), the first
 * position at or above the level wanted.
 */
#define CMD_DB_PHYS             cmd_db_phys_v                           /* the SoC file's rpmh { } */
#define CMD_DB_SIZE             cmd_db_size_v
static uint32_t cmd_db_phys_v, cmd_db_size_v, tcs_offset_v;

#include "cmd_db.h"

static const struct cmd_db_header *cmd_db;

static struct block rsc = { "rsc", 0, 0x10000 };        /* where: the SoC file's rpmh { }, at the start */
#define RSC_TCS_BASE            tcs_offset_v
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04)   /* a bit per TCS: done */
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define TCS_WAIT_FOR_DONE       0x10
#define TCS_CONTROL             0x14
#define TCS_STATUS              0x18                    /* not zero: idle */
#define TCS_ENABLED             0x1c
#define TCS_COMMAND(c)          (0x30 + 20 * (c))       /* message id, address, value, status */
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_WRITE_WAITED      (8u | 1u << 8 | 1u << 16)       /* four bytes, an answer wanted, a write */
#define RPMH_TCS                0                       /* the first of the two for requests made at once */

/* The level position RPMh takes for that rail and level; -1: not found. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t at_rpmh;
	char text[160];
	int at;

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	if (!hakios_cmd_db_valid(cmd_db)) {
		printf("adsp: %u: the boot loader's command database is not there\n", step);
		return -1;
	}
	at_rpmh = hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, 16, &count);
	if (at_rpmh == 0) {
		printf("adsp: %u: RPMh has no \"%s\"\n", step, name);
		return -1;
	}
	at = snprintf(text, sizeof(text), "%s at %#x, levels:", name, at_rpmh);
	for (unsigned l = 0; l < count; l++) {
		at += snprintf(text + at, sizeof(text) - (size_t)at, " %u", levels[l]);
	}
	printf("adsp: %u: RPMh has %s\n", step, text);
	for (unsigned l = 0; l < count; l++) {
		if (levels[l] >= level) {
			*address = at_rpmh;
			return (int)l;
		}
	}
	return -1;
}

/* The two rails at that level (Linux's proxy request), or given back (level 0). True: RPMh has said done. */
static bool rails_locked(uint32_t level);

static bool
rails(uint32_t level)
{
	bool done;
	if (!leaving) hakios_rpmh_lock();
	done = rails_locked(level);
	if (!leaving) hakios_rpmh_unlock();
	return done;
}

static bool
rails_locked(uint32_t level)
{
	static const char *const names[2] = { "lcx.lvl", "lmx.lvl" };
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 }, done = 0;
	uint64_t began;

	for (unsigned r = 0; r < 2; r++) {
		int position = level == 0 ? 0 : rail_position(names[r], level, &addresses[r]);

		if (level == 0) {
			rail_position(names[r], 0, &addresses[r]);
		}
		if (position < 0 || addresses[r] == 0) {
			printf("adsp: %u: no position for %s at level %u: the rails are not asked\n", step, names[r], level);
			return false;
		}
		values[r] = (uint32_t)position;
	}
	need(&rsc);
	/* (the boot loader leaves the trigger set after its last request, done: idle is what the status says) */
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("adsp: %u: TCS %u of the sequencer is busy (status %#x, control %#x): the rails are not asked\n", step, RPMH_TCS,
		    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL));
		return false;
	}
	printf("adsp: %u: about to ask RPMh, through TCS %u, for lcx.lvl (%#x) = %u and lmx.lvl (%#x) = %u (level %u%s)\n", step,
	    RPMH_TCS, addresses[0], values[0], addresses[1], values[1], level, level == 0 ? ": given back" : "");
	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for the audio DSP's rails at level %u", step, level);
	hold();
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	for (unsigned r = 0; r < 2; r++) {
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r), MSGID_WRITE_WAITED);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 4, addresses[r]);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 8, values[r]);
	}
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, 3);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 3);
	hakios_barrier();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("adsp: %u: RPMh %s after %llu us; the commands' status %#x %#x, the TCS's %#x\n", step, done ? "HAS DONE IT" :
	    "HAS NOT SAID DONE", now_us() - began, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 12),
	    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(1) + 12), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS));
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	return done != 0;
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the audio DSP in the shared memory, and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (443) is there: it has run since the phone was started", &words);
	} else {
		printf("adsp: %u: the DSP's SMP2P item (443) is not there: it has not run since the phone was started\n", step);
	}
	printf("adsp: %u: our SMP2P item (429): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need_bells();
	if (sm7150) {
		printf("adsp: %u: no IPCC on this chip: the DSP is rung through APCS (%#x: bit %u for SMP2P, bit %u for GLINK, bit %u "
		    "for the always-on processor)\n", step, (unsigned)apcs.phys + APCS_IPC, APCS_SMP2P_ADSP, APCS_GLINK_ADSP, APCS_AOP);
	} else {
		printf("adsp: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	}
	return smem_partition(SMEM_US, SMEM_ADSP, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define ADSP_MEMORY             adsp_memory     /* dt: the reserved memory the DSP's node points at (memory-region) */
#define ADSP_MEMORY_SIZE        adsp_memory_size
static uint32_t adsp_memory, adsp_memory_size;  /* the board's adsp { } memory and memory_size */
static const char *adsp_firmware = "fw";        /* ... and its firmware directory */
static uint32_t charge_counter_divisor = 1;     /* ... and what its battery manager counts charge in */
#define PAS_ADSP                1               /* dt: qcom,pas-id */

/*
 * A file of /fw on the root file system, read whole into memory of ours: the system image, where
 * userland/build.sh puts fw-audio/ when it makes that image. It is compressed there, which the file
 * system undoes and the reading of the small image's memory below does not; and it is there only
 * once the root is mounted, so only adsp=1, which waits for that on its own thread, finds it so.
 */
static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	char path[64];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/%s/%s", adsp_firmware, name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > ADSP_MEMORY_SIZE) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("adsp: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

static uint32_t image_base, image_base_linked;   /* where the image is linked (its lowest segment; the region's if it is not relocatable) */
static bool from_root;                  /* a file of the image came from the root (for the log) */

/* For the sound (board/sound.c): a file of /fw on the root, read whole into memory of ours, and given back. */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);   /* board/image.c */

const uint8_t *
hakios_adsp_fw_file(const char *name, uint64_t *size)
{
	/*
	 * fw/ of the small image first, where Darwin 26/27's boots have the phone's firmware (firmware/BOARD/fw/;
	 * their system image has no /fw): a copy, so that the caller gives back what it was given either way
	 * (hakios_adsp_fw_free()). Then the root's, as on 16.5.
	 */
	uint64_t found = 0;
	const uint8_t *in_image = hakios_image_file("fw", name, &found, NULL);
	uint8_t *copy;

	if (in_image != NULL && found != 0 && (copy = kalloc_data(found, Z_WAITOK)) != NULL) {
		memcpy(copy, in_image, found);
		*size = found;
		return copy;
	}
	return root_file(name, size);
}

void
hakios_adsp_fw_free(const uint8_t *data, uint64_t size)
{
	uint8_t *ours = __DECONST(uint8_t *, data);

	kfree_data(ours, size);
}

/*
 * A file of fw/ in the small image (ADSP=1 userland/build.sh puts fw-audio/ there), else of the board's firmware
 * directory on the root (above). *owned: whether it is memory of ours, read from the root, to be given back (at *size, its
 * own size), or the small image's, only lent. Each file says it for itself: an image of both kinds is given back file by
 * file, what was lent left alone.
 */
static const uint8_t *
image_file(const char *name, uint64_t *size, bool *owned)
{
	*owned = false;
	{
		const uint8_t *data = hakios_image_file("fw", name, size, NULL);  /* (board/image.c) */

		if (data != NULL) {
			return data;
		}
	}
	{
		const uint8_t *data = root_file(name, size);

		if (data != NULL) {
			from_root = true;
			*owned = true;
			return data;
		}
	}
	printf("adsp: %u: no fw/%s in the small image nor /%s/%s on the root: put the phone's /vendor/firmware_mnt/image/%s into "
	    "fw-audio/ and run SYSTEM=1 userland/build.sh (or ADSP=1, for the small image)\n", step, name, adsp_firmware, name, name);
	return NULL;
}

#include "mdt.h"                    /* the header file and its segments, checked */
#define MAX_SEGMENTS            48

static struct {
	const uint8_t *header;
	uint64_t header_size;
	bool header_owned;
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
		uint64_t owned_size;            /* the file as read from the root, its own size; 0: lent, not ours to give back */
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

/* The image's files given back, those read into memory of ours, each at the size it was read at. */
static void
image_forget(void)
{
	if (image.header != NULL && image.header_owned) {
		void *data = (void *)(uintptr_t)image.header;

		kfree_data(data, image.header_size);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].file != NULL && image.segment[s].owned_size != 0) {
			void *data = (void *)(uintptr_t)image.segment[s].file;

			kfree_data(data, image.segment[s].owned_size);
		}
	}
	bzero(&image, sizeof(image));
	from_root = false;
}

static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0;

	announce("find the audio DSP's image in the small image or on the root, and check it against its own header");
	image_forget();
	image.segments = 0;
	header = image_file("adsp.mdt", &size, &image.header_owned);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	count = mdt_segment_count(header, size, MAX_SEGMENTS, 0x10000);
	if (count == 0) {
		printf("adsp: %u: adsp.mdt is not such a header (%llu bytes)\n", step, size);
		goto fail;
	}
	/*
	 * A relocatable image (every loaded segment has flag bit 27, QCOM_MDT_RELOCATABLE, as the SM7150's has: it is linked at
	 * 0x93c00000, its region is at 0x95700000) is loaded at the region plus the segment's distance from the lowest one
	 * (Linux qcom_mdt_load()), and TrustZone is told the region and the size.
	 */
	{
		bool relocatable = true, any = false;

		image_base = ADSP_MEMORY;
		for (uint32_t i = 0; i < count; i++) {
			mdt_segment(header, i, &segment);
			if (!mdt_loaded(&segment)) {
				continue;
			}
			relocatable &= (segment.flags & 0x08000000u) != 0;
			if (!any || segment.paddr < image_base_linked) {
				image_base_linked = segment.paddr;
			}
			any = true;
		}
		image_base = relocatable && any ? image_base_linked : ADSP_MEMORY;
		if (image_base != ADSP_MEMORY) {
			printf("adsp: %u: a relocatable image linked at %#x is loaded at %#x\n", step, image_base, ADSP_MEMORY);
		}
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		if (!mdt_within(&segment, image_base, ADSP_MEMORY_SIZE)) {
			printf("adsp: %u: segment %u (%#x, %#x bytes) is not within the DSP's memory\n", step, i, segment.paddr,
			    segment.memory_size);
			goto fail;
		}
		for (uint32_t j = 0; j < image.segments; j++) {
			if (!mdt_apart(segment.paddr - image_base, segment.memory_size, image.segment[j].at, image.segment[j].memory_size)) {
				printf("adsp: %u: segment %u (%#x, %#x bytes) is loaded over one before it\n", step, i, segment.paddr,
				    segment.memory_size);
				goto fail;
			}
		}
		image.segment[image.segments].at = segment.paddr - image_base;
		image.segment[image.segments].file_size = segment.file_size;
		image.segment[image.segments].memory_size = segment.memory_size;
		image.segment[image.segments].file = NULL;
		image.segment[image.segments].owned_size = 0;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;
			bool owned = false;

			snprintf(name, sizeof(name), "adsp.b%02u", i);
			image.segment[image.segments].file = image_file(name, &file_size, &owned);
			if (image.segment[image.segments].file == NULL) {
				goto fail;
			}
			image.segment[image.segments].owned_size = owned ? file_size : 0;
			if (file_size != segment.file_size) {
				printf("adsp: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				image.segments++;               /* (for its file to be given back) */
				goto fail;
			}
			files += file_size;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		image.segments++;
	}
	/*
	 * What TrustZone takes: something to load; the lowest segment where the image starts (for a relocatable image its
	 * linked lowest, 0x93c00000 on the Mi 9T, which is put at the region's start; else the region's start itself); and
	 * a header file that is the ELF header, the table and the hashes and nothing else (board/mdt.h, mdt_header_whole():
	 * the hashes follow the table in the .mdt, their p_offset being their place in the unsplit ELF, 0x1000 here; that
	 * check wanted p_offset at the table's end before 2026-12-12, and so refused the real adsp.mdt, logs/160246-run.log).
	 * Each refusal now says which of the three it is, so a run's log tells them apart.
	 */
	{
		bool whole = mdt_header_whole(header, count, size, &hashes);

		if (image.segments == 0 || lowest != image_base || !whole) {
			printf("adsp: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
			    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
			printf("adsp: %u: (%s%s%s)\n", step, image.segments == 0 ? "nothing to load; " : "",
			    lowest != image_base ? "the lowest segment is not where the image starts; " : "",
			    !whole ? "the header file is not the ELF header, the table and one block of hashes after it, and nothing else" : "");
			goto fail;
		}
	}
	image.header = header;
	image.header_size = size;
	image.size = ((highest + 0xfff) & ~0xfffu) - image_base;
	printf("adsp: %u: the image is whole (%s): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x\n", step, from_root ? "from /fw on the root" : "from the small image", size, hashes,
	    image.segments, files, image.size, ADSP_MEMORY_SIZE, ADSP_MEMORY);
	return true;
fail:
	image_forget();
	image.segments = 0;
	return false;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	if (!open && sm7150) {
		/* (Linux's qcom_q6v5_pas goes on when it has no mailbox: the message only keeps the always-on processor's picture right) */
		printf("adsp: %u: no mailbox to the always-on processor: the start goes on without telling it\n", step);
		return true;
	}
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

static LCK_MTX_DECLARE(dsp_lock, &adsp_lock_group);     /* the DSP being started or stopped */
static LCK_MTX_DECLARE(restart_lock, &adsp_lock_group); /* a restart (adsp_restart) under way, against hakios_adsp_stop() */
static bool rails_asked;                /* our request for its rails stands (until it asks for its own, or is shut down) */
static bool dsp_started;
static volatile bool supervise_wanted;  /* supervisor_thread() is to go on watching for a DSP that has given up */
static bool adsp_stopped;               /* hakios_adsp_stop() has run: no supervisor is started, no restart begun (restart_lock) */
static bool restarting;                 /* the DSP is being started again after it gave up (adsp_restart: supervisor_thread()) */
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;

/* board/sm7150_rpmh.c: the bandwidth votes Linux makes around every PAS call (qcom_scm_bw_enable) */
extern int hakios_rpmh_crypto_vote(uint32_t vote);
extern int hakios_rpmh_ddr_vote(uint32_t vote, bool send);

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	int result;
	bool bandwidth = sm7150 && !leaving;

	function |= SCM_64 | SCM_SIP;
	if (bandwidth) {
		/*
		 * An SM7150's TrustZone reaches memory through the crypto engine's path, which Linux (qcom_scm_bw_enable(),
		 * the "interconnects" of its scm node) votes at its most around every PAS call; without it the modem's
		 * PAS_MEM_SETUP came back -3145798 (board/sm7150_rpmh.c, found by the modem's driver). The crypto engine's
		 * is lowered again after the call; the memory's is left (the memory's own driver votes there too).
		 */
		int crypto = hakios_rpmh_crypto_vote(0x3fff), memory = hakios_rpmh_ddr_vote(0x3fff, true);

		printf("adsp: %u: bandwidth votes for TrustZone: crypto engine's path %d, memory %d (0: done)\n", step, crypto, memory);
	}
	printf("adsp: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	result = hakios_scm_call(function, arguments, first, second, third, answer);
	if (bandwidth) {
		(void)hakios_rpmh_crypto_vote(1);
	}
	if (result == SCM_GAVE_UP) {
		printf("adsp: %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf("adsp: %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		printf("adsp: %u: the DSP and we agree on SMP2P: version %u, features %#x\n", step, ours.version & 0xff, features);
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("adsp: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		hakios_barrier();
		ring_dsp(IPCC_SMP2P);
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("adsp: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("adsp: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("adsp: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		if (state & DSP_FATAL) {
			/* (said again here: the link's own word on it may be in the middle of a long run's log, which is lost) */
			show_crash_reason();
		}
		return false;
	}
	need_bells();
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("adsp: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#lx, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, SMEM_PHYS + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the audio DSP to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	hakios_barrier();
	ring_dsp(IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("adsp: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE AUDIO DSP ACKNOWLEDGES THE STOP" : "THE AUDIO DSP DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	hakios_barrier();
	ring_dsp(IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);
static void fastrpc_release(bool from_thread);

/* Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("adsp: %u: %s: the audio DSP is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	if (sm7150 && !leaving && option("adsp_no_shutdown")) {
		/* (the modem's driver found this slow call never answered when made seconds after the start on this chip) */
		printf("adsp: %u: adsp_no_shutdown=1: TrustZone is not asked to shut the audio DSP down; it is left running\n", step);
		return false;
	}
	result = scm("to shut the audio DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT SHUT THE AUDIO DSP DOWN: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		return false;
	}
	printf("adsp: %u: THE AUDIO DSP IS SHUT DOWN\n", step);
	fastrpc_release(false);         /* (FastRPC's memory, whose last call the DSP can no longer answer into) */
	need_bells();
	if (!sm7150) {
		wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
		wr(ipcc.base + IPCC_DISABLE, IPCC_LPASS << 16 | IPCC_GLINK);   /* (both of the two step 7 listened for) */
	}
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	vm_size_t page_bytes;
	uint32_t header_page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	/*
	 * The header's buffer is as big as the header, in one piece of physical memory (Linux's qcom_scm_pas_init_image() uses
	 * dma_alloc_coherent() of the header's size: TrustZone reads it by its physical address, all of it). Before bbeb435b
	 * step 2 refused an adsp.mdt bigger than a page, so one page was enough; since it takes up to 64K (the SM7150's is
	 * 8860 bytes) a page would have been overrun by a bigger one. Boot-arg adsp_header_page=1: one page, as before
	 * (a header bigger than that is then refused here instead of copied past the page).
	 */
	page_bytes = round_page(image.header_size);
	PE_parse_boot_argn("adsp_header_page", &header_page, sizeof(header_page));
	if (header_page != 0 && image.header_size > PAGE_SIZE) {
		printf("adsp: %u: adsp_header_page=1 and a header of %llu bytes: more than a page\n", step, image.header_size);
		return false;
	}
	if (restarting) {
		printf("adsp: %u: the DSP is started again: it was shut down just now, its words in the shared memory are old\n", step);
	} else if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an audio DSP that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("adsp_again")) {
			printf("adsp: %u: THE AUDIO DSP IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (adsp_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("adsp: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 1), in a page of ours");
	if ((page_bytes <= PAGE_SIZE ? kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) : kmem_alloc_contig(kernel_map, &page, page_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT)) != KERN_SUCCESS) {
		printf("adsp: %u: no memory\n", step);
		return false;
	}
	page_bytes = page_bytes <= PAGE_SIZE ? PAGE_SIZE : page_bytes;
	memcpy((void *)page, image.header, image.header_size);
	hakios_cache_flush(page, page + page_bytes);
	hakios_barrier();
	result = scm("to take the audio DSP's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_ADSP, kvtophys(page), 0, &answer);
	/* (TrustZone has taken its copy by the time the call returns: Linux's qcom_scm_pas_init_image() frees it then too) */
	kmem_free(kernel_map, page, page_bytes);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE HEADER: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TRUSTZONE ACCEPTS THE AUDIO DSP'S SIGNATURE FROM THIS KERNEL\n", step);

	announce("tell TrustZone where the image will be");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_ADSP, ADSP_MEMORY, image.size, &answer);
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("adsp: %u: TrustZone takes the place: %#x bytes at %#x\n", step, image.size, ADSP_MEMORY);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < image.segment[s].file_size; b++) {
		word |= (uint64_t)image.segment[s].file[at + b] << (8 * b);
	}
	return word;
}

static bool
step_image(void)
{
	volatile uint64_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the audio DSP's memory (memory of nobody's until TrustZone starts the DSP), "
	    "with zeroes where a segment is longer than its file, and read them back");
	dsp_memory = (volatile uint64_t *)ml_io_map_unmappable(ADSP_MEMORY, ADSP_MEMORY_SIZE, VM_WIMG_WCOMB);
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, ADSP_MEMORY);
	/*
	 * Each segment is written in words of eight bytes where it covers whole words, and byte by byte where it begins or ends
	 * inside one. The Mi 9T's image has segments that do (b11: 0x52 bytes, b12: 0x5bd5, b22: 0xe4): this step refused any such
	 * segment before 2026-12-12, so that image, once step 2 took it, would have stopped here. A word is never written past a
	 * segment's own bytes: two segments can meet inside a word (step 2 only checks that they do not overlap), and the gap
	 * after one belongs to nobody's file. The mapping is write-combining (normal, uncached) memory, where a single byte may be
	 * stored. Read back the same way: `wrong' counts words that differ, and bytes at the ends that differ.
	 */
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint8_t *to = (volatile uint8_t *)dsp_memory + image.segment[s].at;
		uint32_t size = image.segment[s].memory_size, i = 0;

		for (; i < size && ((image.segment[s].at + i) & 7) != 0; i++) {
			to[i] = (uint8_t)segment_word(s, i);
		}
		for (; size - i >= 8; i += 8) {
			*(volatile uint64_t *)(to + i) = segment_word(s, i);
		}
		for (; i < size; i++) {
			to[i] = (uint8_t)segment_word(s, i);
		}
		written += image.segment[s].file_size;
		cleared += image.segment[s].memory_size - image.segment[s].file_size;
	}
	hakios_barrier();
	for (unsigned s = 0; s < image.segments; s++) {
		volatile uint8_t *from = (volatile uint8_t *)dsp_memory + image.segment[s].at;
		uint32_t size = image.segment[s].memory_size, i = 0;

		for (; i < size && ((image.segment[s].at + i) & 7) != 0; i++) {
			wrong += from[i] != (uint8_t)segment_word(s, i);
		}
		for (; size - i >= 8; i += 8) {
			wrong += *(volatile uint64_t *)(from + i) != segment_word(s, i);
		}
		for (; i < size; i++) {
			wrong += from[i] != (uint8_t)segment_word(s, i);
		}
	}
	printf("adsp: %u: %u segments, %llu bytes written and %llu cleared; read back, %llu words of eight bytes differ\n", step,
	    image.segments, written, cleared, wrong);
	hakios_barrier();
	ml_io_unmap((vm_offset_t)dsp_memory, ADSP_MEMORY_SIZE);
	image_written = wrong == 0;
	image_forget();                         /* (it is in the DSP's memory now: what was read of the root, given back) */
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0, 0x1000 }; /* where: the SoC file's ipc { }, at the start */
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

/* GLINK's items in our partition with the audio DSP (more at the GLINK section below) */
#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480
#define GLINK_OUR_QUEUE_BYTES   16384   /* Linux's qcom_glink_smem_register(): SZ_16K, its tx_pipe */

/*
 * An item of ours made in the partition, as Linux's qcom_smem_alloc_private() makes one (board/wifi.c: our_item_make()):
 * ITEM with BYTES of data behind its entry, rounded up to 8 (the rest is the entry's padding_data), ZERO: its bytes
 * zeroed before the mark moves past it (GLINK's descriptor: its heads and tails must start at 0).
 */
static bool
item_make(uint32_t partition, uint32_t item, uint32_t bytes, bool zero)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (bytes + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);         /* (the Wi-Fi's start allocates under the same hardware lock) */
	need(&smem_lock);
	printf("adsp: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, item, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("adsp: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("adsp: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == item ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("adsp: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("adsp: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | item << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - bytes);
	smem_poke(partition + at + 12, 0);
	if (zero) {
		for (uint32_t word = 0; word < item_size; word += 4) {
			smem_poke(partition + at + (uint32_t)sizeof(entry) + word, 0);
		}
	}
	hakios_barrier();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	hakios_barrier();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("adsp: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

static bool
our_item_make(uint32_t partition)
{
	return item_make(partition, ITEM_SMP2P_OURS, (uint32_t)sizeof(struct smp2p), false);
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (429) in our partition with the audio DSP, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("adsp: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("adsp: %u: item %u is there, at %#lx: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	} else {
		if (!our_item_make(partition)) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("adsp: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("adsp: %u: item %u made, at %#lx\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + our_item);
	}
	/*
	 * GLINK's descriptor (478, 32 bytes: the two queues' heads and tails) and our queue (479, 16 KB) are ours to make,
	 * as Linux's qcom_glink_smem_register() makes them with qcom_smem_alloc() at its probe, before the DSP starts; the
	 * DSP makes only its own queue (480). On the Wi-Fi's edge the boot chain had made them, so nothing here ever did:
	 * logs/161651-run.log, the DSP up and 478 and 480 there, then step 8 "ours 0 of 0 bytes". Made only when absent
	 * (a kernel before this one, or the DSP, may have made them); the descriptor zeroed, as qcom_smem_alloc leaves
	 * fresh memory and both sides start at head = tail = 0.
	 */
	{
		uint32_t have = 0;

		if (smem_item(ITEM_GLINK_DESCRIPTOR, &have) == 0) {
			if (!item_make(partition, ITEM_GLINK_DESCRIPTOR, 32, true)) {
				return false;
			}
			printf("adsp: %u: GLINK's descriptor (item %u) made, 32 bytes, zeroed\n", step, ITEM_GLINK_DESCRIPTOR);
		} else {
			printf("adsp: %u: GLINK's descriptor (item %u) is there, %u bytes\n", step, ITEM_GLINK_DESCRIPTOR, have);
		}
		have = 0;
		if (smem_item(ITEM_GLINK_OUR_QUEUE, &have) == 0) {
			if (!item_make(partition, ITEM_GLINK_OUR_QUEUE, GLINK_OUR_QUEUE_BYTES, false)) {
				return false;
			}
			printf("adsp: %u: our GLINK queue (item %u) made, %u bytes\n", step, ITEM_GLINK_OUR_QUEUE, GLINK_OUR_QUEUE_BYTES);
		} else {
			printf("adsp: %u: our GLINK queue (item %u) is there, %u bytes\n", step, ITEM_GLINK_OUR_QUEUE, have);
		}
	}
	/* zeroes; from processor 0 to 2, room for 16 entries, "master-kernel" at zero, feature bit 0; last the version */
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	hakios_barrier();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_ADSP << 16);
	/*
	 * "master-kernel" at zero; with the boot-arg adsp_smp2p (or adsp_sensors) "sleepstate" and "rdbg" after it, the two other words Android's
	 * device tree gives the DSP (smp2p-adsp-out: sleepstate_smp2p_out and rdbg): the DSP's sensor domain has a
	 * "sleepstate_see" of its own that answers the first, and it may wait to see the entry before it goes on. "sleepstate"
	 * says "awake" (bit 12), as Android's smp2p_sleepstate.c sets it at its probe, before the DSP is started (0 would tell
	 * the DSP the phone's processors are suspended); "rdbg" zero.
	 */
	for (uint32_t entry = 0; entry < (fix.smp2p ? 3u : 1u); entry++) {
		bzero(name, sizeof(name));
		strlcpy((char *)name, entry == 0 ? OUR_ENTRY_STOP : entry == 1 ? "sleepstate" : "rdbg", sizeof(name));
		for (uint32_t word = 0; word < 4; word++) {
			smem_poke(our_item + SMP2P_AT_NAME(entry) + 4 * word, name[word]);
		}
		smem_poke(our_item + SMP2P_AT_VALUE(entry), entry == 1 ? 1u << 12 : 0);
	}
	smem_poke(our_item + SMP2P_AT_COUNTS, 16 | (fix.smp2p ? 3u : 1u) << 16);
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	hakios_barrier();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	hakios_barrier();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need_bells();
	ring_dsp(IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("adsp: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel (this phone, dmesg): the image loaded at 8.92 s, "brought out of reset" at
 * 9.10, "error ready" 40 ms later; the audio services' protection domain up at 9.39.
 * Here (runs 085341 and later): the DSP's SMP2P item appears 17 ms after TrustZone returns, with
 * a ring of its SMP2P and GLINK doorbells; at 41 ms "slave-kernel" says 6, up and asking for its
 * own power, and our request for the rails is given back; at 2.2 s it adds "sleepstate_see".
 * Asked to stop, it acknowledges within 25 ms (0x10e), and it starts again in the same session.
 */
static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("adsp: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("adsp_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the audio DSP's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need_bells();
	for (unsigned i = 0; !sm7150 && i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_LPASS; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	if (!sm7150) {
		put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_SMP2P);
		put(&ipcc, "listened for", IPCC_ENABLE, IPCC_LPASS << 16 | IPCC_GLINK);
	}
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	if (!rails(384)) {
		if (!sm7150) {
			lck_mtx_unlock(&dsp_lock);
			return false;
		}
		printf("adsp: %u: THE RAILS WERE NOT ASKED FOR: going on (the boot loader may have left them high enough)\n", step);
	} else {
		rails_asked = true;
	}
	if (!mailbox_send("{class: image, res: load_state, name: adsp, val: on}")) {
		if (!sm7150) {
			rails(0);
			rails_asked = false;
			lck_mtx_unlock(&dsp_lock);
			return false;
		}
		printf("adsp: %u: THE ALWAYS-ON PROCESSOR WAS NOT TOLD: going on\n", step);
	}
	result = scm("to authenticate the audio DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	if (result != 0 || answer != 0) {
		printf("adsp: %u: TRUSTZONE DOES NOT START THE AUDIO DSP: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: adsp, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("adsp: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE AUDIO DSP OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			/*
			 * (on a restart, adsp_restart, nothing is masked here: dsp_item_clear() has zeroed what the earlier run left, and
			 * the DSP says "up" some 17 ms after the start -- a first second's words left unread would hide it for good, since
			 * only a change is looked at; a stale "given up" left by a failed clear ends the restart, as it should)
			 */
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("adsp: %u: THE AUDIO DSP SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				printf("adsp: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
				    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if ((state & DSP_FATAL)) {
				printf("adsp: %u: THE AUDIO DSP SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("adsp: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (429) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && smem_peek(partition, &header, sizeof(header))) {
			printf("adsp: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				smem_peek(partition + at, &entry, sizeof(entry));
				printf("adsp: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0) {
		printf("adsp: %u: %s\n", step, spoke ? "THE AUDIO DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE AUDIO DSP");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* ---- GLINK (board/wifi.c; items 478 to 480 of our partition with the audio DSP) ------------------- */

#include "glink_queue.h"             /* the descriptor's words, and the arithmetic of the two queues' marks */

#define GLINK_INTENT_REUSE      1u

struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

/*
 * The channels we answer when the DSP opens them, each with our number for it and the intents
 * we give it when it is open both ways (how many buffers of which size the DSP may send into):
 * IPCRTR, which carries QRTR (dt: qcom,intents of qcom,adsp_qrtr), and apr_audio_svc, which
 * carries APR, the audio services' own protocol (below; Android's apr_tal_rpmsg.c asks for no
 * particular intents: what the DSP sends there is a few hundred bytes, up to a few kilobytes).
 */
enum { CHANNEL_QRTR, CHANNEL_APR, CHANNEL_PMIC, CHANNEL_SSR, CHANNEL_FASTRPC, CHANNELS };

struct glink_channel {
	const char *name;
	uint32_t ours;                          /* our number for it */
	struct {
		uint32_t size, count;
	} intents[3];
	bool off;                               /* not answered when the DSP opens it (the ones the boot-arg adsp_chan turns on, below) */
	uint32_t theirs;                        /* the DSP's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[64];                    /* what we may send into */
	struct {
		uint32_t size, fill;
		uint8_t *data;
		bool dropping;                  /* a packet too long for it is being let go of, piece by piece, to its end */
	} our_intents[24];                      /* what the DSP may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	struct glink_packet *first, *last;      /* received, in order */
	uint32_t openings;                      /* how many times it has been open both ways since step 9 took up the link */
};

static LCK_MTX_DECLARE(glink_lock, &adsp_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	bool given_up;                          /* the DSP has said it has given up: nothing sent waits for it any more */
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];                     /* the channels the DSP opens that nobody here speaks (for the log) */
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
		[CHANNEL_APR] = { .name = "apr_audio_svc", .ours = 2, .intents = { { 0x200, 8 }, { 0x1000, 4 }, { 0x2000, 2 } } },
		/* the battery manager's (battmgr below): answers of a few dozen bytes, a name of 128 */
		[CHANNEL_PMIC] = { .name = "PMIC_RTR_ADSP_APPS", .ours = 3, .intents = { { 0x200, 6 }, { 0x1000, 2 }, { 0, 0 } } },
		/*
		 * The two the Android kernel's device tree binds as well (sm6150.dtsi: glink-edge of qcom,lpass, "glink_ssr" and
		 * "fastrpcglink-apps-dsp") and the DSP opens on every start: glink_ssr is how the processors tell each other that one
		 * of them restarts, and the FastRPC channel is where the DSP's user domains (the sensors' among them) call for the
		 * files and the registry that only the phone's side has. Not answered unless the boot-arg adsp_chan (or adsp_sensors)
		 * says so; what arrives on them is written to the log and let go of (extra_input()), nothing is answered.
		 */
		[CHANNEL_SSR] = { .name = "glink_ssr", .ours = 4, .off = true, .intents = { { 0x200, 4 }, { 0, 0 }, { 0, 0 } } },
		[CHANNEL_FASTRPC] = { .name = "fastrpcglink-apps-dsp", .ours = 5, .off = true,
		    .intents = { { 0x800, 5 }, { 0x40, 16 }, { 0, 0 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink_queues_usable(glink.ours_size, glink.theirs_size);
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32) {
		printf("adsp: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("adsp: %u: GLINK's descriptor at %#lx: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, SMEM_PHYS + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("adsp: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		hakios_barrier();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t unread = glink_queue_unread(smem_word(glink.descriptor + GLINK_THEIR_HEAD),
	    smem_word(glink.descriptor + GLINK_THEIR_TAIL), glink.theirs_size);

	/* (the head read before the bytes it says are there: the DSP wrote them before it moved the head) */
	hakios_barrier();
	return unread;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	glink_queue_peek(smem + glink.theirs, glink.theirs_size, smem_word(glink.descriptor + GLINK_THEIR_TAIL), offset, to, count);
}

static void
glink_advance(uint32_t count)
{
	/* (every byte of them read before the tail gives their room back to the DSP) */
	hakios_barrier();
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL,
	    glink_queue_after(smem_word(glink.descriptor + GLINK_THEIR_TAIL), count, glink.theirs_size));
}

static uint32_t
glink_room(void)
{
	return glink_queue_room(smem_word(glink.descriptor + GLINK_OUR_HEAD), smem_word(glink.descriptor + GLINK_OUR_TAIL),
	           glink.ours_size);
}

static void link_kick(void);

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	(void)glink_queue_put(queue, glink.ours_size, head, first, first_length, second, second_length);
	hakios_barrier();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, glink_queue_after(head, padded, glink.ours_size));
	hakios_barrier();
	ring_dsp(IPCC_GLINK);
	link_kick();
	glink.said++;
	return true;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	bool sent = glink_put(&message, sizeof(message), more, more_length);

	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		printf("adsp: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data != NULL && channel->our_intents[i].size != size) {
		/* (a slot offered before at another size: its buffer given back, not dropped -- the DSP decides the sizes) */
		kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
		channel->our_intents[i].data = NULL;
	}
	if (channel->our_intents[i].data == NULL) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* Everything the DSP has put into its queue, taken out and acted on (Linux's qcom_glink_native_rx()). With glink_lock held. */
static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length;
		uint64_t whole;
		uint32_t piece = 0;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			piece = words[0];
		}
		whole = glink_message_length(&message, piece);   /* (64 bits: the counts are the DSP's) */
		length = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
		if (whole > glink.theirs_size - 8) {
			printf("adsp: glink: A MESSAGE OF %u BYTES (%s %u %#x): not believed, and nothing more is read\n", length,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		glink.heard++;
		if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
		    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			glink.trace--;
			printf("adsp: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0 && !glink.channel[c].off) {
					channel = &glink.channel[c];
				}
			}
			if (channel == NULL) {
				printable(name, sizeof(name), name, sizeof(name));      /* (for the log, here and in step 9's) */
				printf("adsp: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
				    message.param1);
				for (unsigned i = 0; i < 4; i++) {
					if (glink.others[i][0] == 0) {
						strlcpy(glink.others[i], name, sizeof(glink.others[i]));
						break;
					}
				}
				break;
			}
			printf("adsp: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
			    name, message.param1, channel->ours);
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t size = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				int place = -1;

				glink_peek(words, 8 + 8 * i, 8);
				/*
				 * (an intent we know of, told again, in its place -- looked for among all of them before a free one is
				 * taken: a free place before it, of an intent taken back, would have it twice, the old size kept beside
				 * the new, and a message sent into it at the old)
				 */
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (channel->their_intents[n].there && channel->their_intents[n].id == words[1]) {
						place = (int)n;
						break;
					}
					if (!channel->their_intents[n].there && place < 0) {
						place = (int)n;
					}
				}
				if (place >= 0) {
					channel->their_intents[place].there = true;
					channel->their_intents[place].in_use = false;
					channel->their_intents[place].size = words[0];
					channel->their_intents[place].id = words[1];
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				bool granted = glink_offer(channel, message.param2);

				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			/*
			 * (the DSP answers with its own number for the channel, as it names it in everything it sends -- Linux's
			 * qcom_glink_handle_intent_req_ack() looks it up among the remote's numbers --, and its numbers and ours
			 * are counted apart: its refusal on its channel 1 is not the answer to what our channel 1 waits for)
			 */
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				channel->request_answered = true;
				channel->request_granted = message.param2 != 0;
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count) {
				printf("adsp: glink: < data of %u bytes on channel %u for intent %u: NOT OURS, dropped\n", words[0],
				    message.param1, message.param2);
				glink_advance(length);
				break;
			}
			if (channel->our_intents[intent].dropping ||
			    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				/*
				 * Too much for the intent: the whole packet is let go of, the pieces still to come with it, and the
				 * intent given back at its end -- not kept by the DSP as used for good, nor half filled for the next.
				 */
				if (!channel->our_intents[intent].dropping) {
					printf("adsp: glink: < data of %u bytes on channel %u for intent %u: TOO MUCH, the packet dropped\n",
					    words[0], message.param1, message.param2);
				}
				channel->our_intents[intent].dropping = words[1] != 0;
				channel->our_intents[intent].fill = 0;
				glink_advance(length);
				if (words[1] == 0) {
					glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
				}
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			ring_dsp(IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				printf("adsp: glink: THE DSP CLOSES \"%s\": closed from our side too, to be opened afresh if it opens it again\n",
				    channel->name);
				if (channel->asked) {
					glink_say(GLINK_CLOSE, channel->ours, 0, NULL, 0);
				}
				/* (as at the start: its intents and ours forgotten -- ours offered again, in the same memory, on a reopening) */
				channel->open = false;
				channel->theirs = 0;
				channel->asked = channel->acknowledged = false;
				bzero(channel->their_intents, sizeof(channel->their_intents));
				channel->our_intent_count = 0;
				for (unsigned n = 0; n < sizeof(channel->our_intents) / sizeof(channel->our_intents[0]); n++) {
					channel->our_intents[n].fill = 0;
					channel->our_intents[n].dropping = false;
				}
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			printf("adsp: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
			    message.param1, message.param2);
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				channel->openings++;
				printf("adsp: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

/*
 * One whole message to the DSP on a channel; waits up to five seconds for an intent of the DSP's that it fits, and
 * not at all once the DSP has said it has given up: a DSP that has died gives no intent back (board/wifi.c).
 */
static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken || glink.given_up) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- QRTR: hello, and the services the DSP tells of (board/wifi.c, without ports of our own yet) ---- */

#include "qrtr_frame.h"             /* the header in either version, its constants, and where the datagram is */

static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_peer, qrtr_in, qrtr_out, qrtr_hellos, qrtr_lookups;
static uint32_t qrtr_hello_answered;    /* the opening of "IPCRTR" (its count) whose hello has been answered; 0: none */

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = QRTR_US;
	packet->from_port = from_port;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	qrtr_out += error == 0;
	return error;
}

/* ---- QRTR services of our own: what the DSP's sensor domain may be waiting for (adsp_qmi, adsp_tftp) ---------- */

/*
 * On Linux a node announces its own services to the others with NEW_SERVER, right after the hello, and answers a lookup
 * for one with the same message (net/qrtr/ns.c: announce_servers(), lookup_notify()); the DSP's router does the same
 * for the 10 services it told us of. We have told it of none, and the DSP's sensor domain has code that looks for two
 * services only the phone's side has (the protection-domain locator, "Attempting APSS Service Locator Server connection",
 * and the remote file system's TFTP, tftp_socket_ipcr_modem.c); until they answer, its initialisation may stand still and its
 * 40 s start-up timer bites (the comment of fixes_read(), above). Each service has a port of ours; what comes in on it is
 * written to the log, the first ones in hex, so that a run shows what the DSP really asks even where the answer is wrong.
 *
 * Fail-safe: every request gets an answer (a QMI request we do not know is answered "malformed", a TFTP one with an error),
 * and nothing here reads more than the datagram's own bytes.
 */
#define QRTR_SERVICE_LOCATOR    0x40u           /* QMI: the protection domains' locator (Linux: service-locator-private.h) */
#define QRTR_PORT_LOCATOR       0x100u
#define QRTR_SERVICE_TFTP       4096u           /* tqftpserv's service (from memory, not checked: adsp_tftp_instance= tries another) */
#define QRTR_PORT_TFTP          0x101u

static uint32_t qrtr_ours_seen;         /* datagrams to our ports, for the log (the first 40 in hex) */

static void
hex_line(char *line, size_t size, const uint8_t *data, uint32_t length)
{
	size_t at = 0;

	line[0] = 0;
	for (uint32_t i = 0; i < length && i < 48 && at + 3 < size; i++) {
		at += (size_t)snprintf(line + at, size - at, "%02x", data[i]);
	}
}

/* Our services that the DSP is told of: NEW_SERVER for each, to `port' of `node' (the control port, or a client that looked). */
static void
qrtr_announce(uint32_t node, uint32_t port, uint32_t looked_service, uint32_t looked_instance /* (as on the wire: version | instance << 8) */)
{
	struct {
		bool on;
		uint32_t service, version, instance, port;
	} ours[2] = {
		{ fix.qmi, QRTR_SERVICE_LOCATOR, 1, 1, QRTR_PORT_LOCATOR },
		{ fix.tftp, QRTR_SERVICE_TFTP, 1, fix.tftp_instance, QRTR_PORT_TFTP },
	};

	for (unsigned i = 0; i < 2; i++) {
		struct qrtr_control control = { .command = QRTR_NEW_SERVER };
		int error;

		if (!ours[i].on || (looked_service != 0 && looked_service != ours[i].service) ||
		    (looked_instance != 0 && looked_instance != (ours[i].version | ours[i].instance << 8))) {
			continue;
		}
		control.words[0] = ours[i].service;
		control.words[1] = ours[i].version | ours[i].instance << 8;
		control.words[2] = QRTR_US;
		control.words[3] = ours[i].port;
		error = qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, node, port, &control, sizeof(control));
		printf("adsp: qrtr: OUR SERVICE %u (%#x), instance %u, at port %#x told to node %u: %s\n", ours[i].service, ours[i].service,
		    ours[i].instance, ours[i].port, node, error == 0 ? "SENT" : "NOT SENT");
	}
}

/* One QMI response (Linux: drivers/soc/qcom/qmi_interface.c): type 2, the request's transaction, the message, its TLVs. */
static void
qmi_respond(const struct qrtr_header *to, uint16_t transaction, uint16_t message, const uint8_t *tlvs, uint16_t tlv_length)
{
	uint8_t packet[7 + 32];
	int error;

	if (tlv_length > sizeof(packet) - 7) {
		return;
	}
	packet[0] = 2;
	packet[1] = (uint8_t)transaction;
	packet[2] = (uint8_t)(transaction >> 8);
	packet[3] = (uint8_t)message;
	packet[4] = (uint8_t)(message >> 8);
	packet[5] = (uint8_t)tlv_length;
	packet[6] = (uint8_t)(tlv_length >> 8);
	memcpy(packet + 7, tlvs, tlv_length);
	error = qrtr_out_packet(QRTR_DATA, QRTR_PORT_LOCATOR, to->from_node, to->from_port, packet, 7u + tlv_length);
	if (error != 0) {
		printf("adsp: qrtr: the locator's answer %#x is not sent (%d)\n", message, error);
	}
}

/*
 * The locator, as an empty database: it knows no domain for any service (so a client that asks for a domain's list is
 * told there are none, which Linux's pd-mapper does for a name it does not have) and takes every registration. The
 * names asked for are written to the log: that is what the next run's answer is made from.
 */
static void
locator_input(const struct qrtr_header *header, const uint8_t *data, uint32_t length)
{
	static const uint8_t success[] = { 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
	static const uint8_t malformed[] = { 0x02, 0x04, 0x00, 0x01, 0x00, 0x01, 0x00 };
	static const uint8_t no_domains[] = {
		0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,        /* result: success */
		0x10, 0x02, 0x00, 0x00, 0x00,                    /* total_domains: 0 */
		0x11, 0x02, 0x00, 0x01, 0x00,                    /* db_rev_count: 1 */
	};
	uint16_t transaction, message, size;
	char name[72];

	if (length < 7) {
		return;
	}
	transaction = (uint16_t)(data[1] | data[2] << 8);
	message = (uint16_t)(data[3] | data[4] << 8);
	size = (uint16_t)(data[5] | data[6] << 8);
	if (data[0] != 0 || size > length - 7) {
		printf("adsp: qrtr: the locator was sent a QMI message of type %u (%u bytes of %u): left unanswered\n", data[0], size,
		    length - 7);
		return;
	}
	/*
	 * (the first TLV's string, when it is one: a name asked for, or a domain registered. A string that is a whole TLV has
	 * no length byte of its own -- the TLV's length is the string's: qmi_encdec.c, qmi_encode_string_elem() at level 1)
	 */
	bzero(name, sizeof(name));
	if (size >= 3 && data[7] == 0x01) {
		uint32_t string = (uint32_t)(data[8] | data[9] << 8);

		printable(name, sizeof(name), data + 10, string <= (uint32_t)size - 3 ? string : (uint32_t)size - 3);
	}
	switch (message) {
	case 0x20:
		printf("adsp: qrtr: THE LOCATOR IS ASKED to tell of database updates: yes\n");
		qmi_respond(header, transaction, message, success, sizeof(success));
		break;
	case 0x21:
		printf("adsp: qrtr: THE LOCATOR IS ASKED for the domains of the service \"%s\": none\n", name);
		qmi_respond(header, transaction, message, no_domains, sizeof(no_domains));
		break;
	case 0x22:
		printf("adsp: qrtr: THE LOCATOR IS TOLD the services of the domain \"%s\" (%u bytes): taken\n", name, size);
		qmi_respond(header, transaction, message, success, sizeof(success));
		break;
	default:
		printf("adsp: qrtr: THE LOCATOR IS ASKED a message it does not know (%#x, %u bytes): answered as malformed\n", message, size);
		qmi_respond(header, transaction, message, malformed, sizeof(malformed));
		break;
	}
}

/* One TFTP packet to the file service: (RFC 1350; the remote file system's client of the DSP, over QRTR datagrams). */
static void
tftp_send(const struct qrtr_header *to, const void *packet, uint32_t length)
{
	int error = qrtr_out_packet(QRTR_DATA, QRTR_PORT_TFTP, to->from_node, to->from_port, packet, length);

	if (error != 0) {
		printf("adsp: qrtr: the file service's answer is not sent (%d)\n", error);
	}
}

/*
 * Reads are answered "file not found", writes are taken (the client may probe the service with a write, "/readwrite/
 * server_check.txt": an OACK for the options it asked for, which are echoed, and an ACK for each block, nothing kept).
 * The answers come from the port the request went to: the datagram's own node and port say where they go.
 */
static void
tftp_input(const struct qrtr_header *header, const uint8_t *data, uint32_t length)
{
	static const uint8_t not_found[] = { 0, 5, 0, 1, 'F', 'i', 'l', 'e', ' ', 'n', 'o', 't', ' ', 'f', 'o', 'u', 'n', 'd', 0 };
	uint16_t opcode;
	char name[64];

	if (length < 4) {
		return;
	}
	opcode = (uint16_t)(data[0] << 8 | data[1]);
	switch (opcode) {
	case 1:
	case 2: {
		uint8_t answer[160];
		uint32_t at = 2, out = 2;

		printable(name, sizeof(name), data + 2, length - 2);
		printf("adsp: qrtr: THE FILE SERVICE IS ASKED to %s \"%s\" (%u bytes)\n", opcode == 1 ? "read" : "write", name, length);
		if (opcode == 1) {
			tftp_send(header, not_found, sizeof(not_found));
			break;
		}
		/* "filename\0mode\0", and then the options as pairs "option\0value\0": past the first two strings */
		for (unsigned n = 0; n < 2; n++) {
			while (at < length && data[at] != 0) {
				at++;
			}
			at++;
		}
		answer[0] = 0;
		answer[1] = 6;
		while (at < length) {
			uint32_t first = at, first_end, second, second_end;
			char option_name[16];

			while (at < length && data[at] != 0) {
				at++;
			}
			first_end = at++;
			second = at;
			while (at < length && data[at] != 0) {
				at++;
			}
			if (first_end >= length || at >= length) {
				break;                  /* (not ended by a zero: not a pair) */
			}
			second_end = at++;
			printable(option_name, sizeof(option_name), data + first, first_end - first);
			for (char *c = option_name; *c != 0; c++) {
				*c = *c >= 'A' && *c <= 'Z' ? (char)(*c + 32) : *c;     /* (RFC 2347: the names are not case sensitive) */
			}
			if (strcmp(option_name, "blksize") != 0 && strcmp(option_name, "tsize") != 0 &&
			    strcmp(option_name, "timeout") != 0) {
				continue;               /* (an option we do not know is left out of the answer: the client does without) */
			}
			if (out + (first_end - first) + (second_end - second) + 4 + 8 > sizeof(answer)) {
				break;
			}
			memcpy(answer + out, data + first, first_end - first + 1);
			out += first_end - first + 1;
			if (strcmp(option_name, "blksize") == 0) {
				uint32_t blocks = 0;

				for (uint32_t i = second; i < second_end && blocks < 100000; i++) {
					blocks = blocks * 10 + (uint32_t)(data[i] - '0');
				}
				/* (at most 1024: a block and its four bytes fit the intents we gave the DSP's datagrams) */
				if (blocks > 1024 || second_end - second > 5) {
					memcpy(answer + out, "1024", 5);
					out += 5;
					continue;
				}
			}
			memcpy(answer + out, data + second, second_end - second + 1);
			out += second_end - second + 1;
		}
		if (out > 2) {
			tftp_send(header, answer, out);
		} else {
			static const uint8_t ack0[] = { 0, 4, 0, 0 };

			tftp_send(header, ack0, sizeof(ack0));
		}
		break;
	}
	case 3: {
		uint8_t ack[4] = { 0, 4, data[2], data[3] };

		tftp_send(header, ack, sizeof(ack));
		break;
	}
	case 5:
		printf("adsp: qrtr: THE FILE SERVICE IS TOLD an error: %u (\"%s\")\n", (uint32_t)(data[2] << 8 | data[3]),
		    printable(name, sizeof(name), data + 4, length - 4));
		break;
	default:
		break;
	}
}

/* ---- the DSP's sensors: a client of QMI service 400 (boot-arg adsp_see) ----------------------------------- */

/*
 * What the sensors' domain of the DSP (its "SEE", the sensor engine) offers a client on the phone's side: the QMI service
 * 400, which carries protobuf messages to its sensors by their SUID (board/sensors_see.h says what is on the wire, and the
 * client itself -- what it asks, what it does with the answers -- is there, apart from the link, and tested on the host). This
 * section is the link's side of it: a port of ours (0x102), the service found by its NEW_SERVER, the datagrams in and out.
 *
 * Event driven on the link's thread, like the locator, with no timer and no wait of its own: a request is sent from the
 * NEW_SERVER or the SUID event that calls for it (glink_send's own wait, five seconds at most, is the only one), and every
 * datagram that comes in is looked at once and let go of. Off unless the boot-arg adsp_see is given. The end of the run tells the DSP the
 * client has gone (QRTR's DEL_CLIENT), which makes it stop the streams; the DSP is shut down right after that anyway.
 */
#include "sensors_see.h"
#include "sensors_see_hid.h"
#include <sys/board/motion.h>

#define QRTR_PORT_SEE   0x102u

/* adsp_see_hid and its two (what Darwin is given of the sensors' client, below), read after adsp_see's own; from fixes_read() */
static void
fixes_read_see_hid(void)
{
	/* (by default as far as hakios_adsp_see_default() says, and only where the sensors are streamed: no line for a default not taken) */
	fix.see_hid = fix.see >= 2 && (fix.see_stream & SEE_ACCEL) != 0 ? hakios_adsp_see_default() : 0;
	PE_parse_boot_argn("adsp_see_hid", &fix.see_hid, sizeof(fix.see_hid));
	fix.see_hid = fix.see_hid > 2 ? 2 : fix.see_hid;
	fix.see_hid_ms = SEE_HID_MS_DEFAULT;
	PE_parse_boot_argn("adsp_see_hid_ms", &fix.see_hid_ms, sizeof(fix.see_hid_ms));
	fix.see_hid_flip = 0;
	PE_parse_boot_argn("adsp_see_hid_flip", &fix.see_hid_flip, sizeof(fix.see_hid_flip));
	if (fix.see_hid != 0 && (fix.see < 2 || (fix.see_stream & SEE_ACCEL) == 0)) {
		printf("adsp: see: adsp_see_hid=%u is not taken: it needs adsp_see=2 with the accelerometer streamed (adsp_see_stream bit 0)\n",
		    fix.see_hid);
		fix.see_hid = 0;
	}
	if (fix.see_hid != 0) {
		printf("adsp: the sensors' samples are given to Darwin (adsp_see_hid=%u): at most every %u ms, flip mask %#x%s\n", fix.see_hid,
		    fix.see_hid_ms, fix.see_hid_flip & 7, fix.see_hid >= 2 ? ", and the orientation straight to backboardd" : "");
	}
	if (fix.see_env != 0) {
		printf("adsp: the DSP's other sensors are given to the phone (adsp_see_env=%u): %s%s%s\n", fix.see_env,
		    (fix.see_env & 1) ? "light to the backlight (hakios_als_report), " : "", (fix.see_env & 2) ? "proximity to Darwin's HID, " : "",
		    (fix.see_env & 4) ? "magnetometer to Darwin's HID" : "");
	}
}


static struct see_client see;
static LCK_MTX_DECLARE(see_lock, &adsp_lock_group);     /* the link's thread (the datagrams) against the run's end */
static uint32_t see_seen;                               /* datagrams of the service, the first 20 in hex */
static struct see_hid see_hid;                          /* what Darwin is given of them (adsp_see_hid), under see_lock */
/* (see_dark's state, below at adsp_see_dark_poll()) */
static volatile bool see_want_dark;             /* hakios_adsp_dark(): what the backlight wants */
static bool see_dark_applied;                   /* the link thread's: the streams are in their dark state */
static uint32_t see_wake_phase;                 /* 0 nothing to report, 1 waiting for the configurations, 2 waiting to count events */
static uint32_t see_wake_base, see_wake_expected, see_wake_events[SEE_TYPES];
static uint64_t see_wake_deadline_us;
static bool see_hid_told;                               /* the first sample given is in the log */

/*
 * The other sensors (adsp_see_env; sensors_see_hid.h's see_env says what they are made of): kept here for the three sysctls
 * of hw.sensors that backboardd's library reads (userland/userland/src/hid_sensors.h) and for the log, under see_lock.
 * The light goes straight on to the backlight (backlight.c).
 */
extern void hakios_als_report(uint32_t millilux, const char *source);
static struct see_env see_env;
static uint32_t env_als_n, env_als_mlx, env_prox_n, env_prox_near, env_mag_n;
static uint64_t env_als_time, env_prox_time, env_mag_time;
static int32_t env_mag_nt[3];

static void
env_als(__unused void *context, uint32_t millilux)
{
	env_als_n++;
	env_als_mlx = millilux;
	env_als_time = mach_absolute_time();
	if (env_als_n <= 5 || (env_als_n <= 60 && env_als_n % 10 == 0)) {
		printf("adsp: see: LIGHT #%u: %u.%03u lux, given to the backlight (hakios_als_report \"see\")\n", env_als_n,
		    millilux / 1000, millilux % 1000);
	}
	hakios_als_report(millilux, "see");
}

static void
env_prox(__unused void *context, bool near, bool first)
{
	env_prox_n++;
	env_prox_near = near;
	env_prox_time = mach_absolute_time();
	printf("adsp: see: PROXIMITY %s%s (change #%u)\n", near ? "NEAR" : "FAR", first ? " (the first reading)" : "", env_prox_n);
	hakios_sense_bump(HAKIOS_SENSE_PROX);   /* (called on a change only: sensors_see_hid.h) */
}

static void
env_mag(__unused void *context, const int32_t nano_tesla[3])
{
	env_mag_n++;
	for (unsigned i = 0; i < 3; i++) {
		env_mag_nt[i] = nano_tesla[i];
	}
	env_mag_time = mach_absolute_time();
	if (env_mag_n <= 3 || env_mag_n == 100) {
		printf("adsp: see: MAGNETOMETER #%u: %d %d %d nT on Darwin's axes\n", env_mag_n, nano_tesla[0], nano_tesla[1], nano_tesla[2]);
	}
	hakios_sense_bump(HAKIOS_SENSE_MAG);    /* (the put-out one: sensors_see_hid.h calls this every adsp_see_hid_ms at most) */
}

/* hw.sensors.als "N TIME MILLILUX", .prox "N TIME NEAR", .mag "N TIME X Y Z" (nano-tesla): one reading each, whole */
static int
sysctl_env_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	char text[96];

	lck_mtx_lock(&see_lock);
	if (arg1 == &env_als_n) {
		snprintf(text, sizeof(text), "%u %llu %u", env_als_n, (unsigned long long)env_als_time, env_als_mlx);
	} else if (arg1 == &env_prox_n) {
		snprintf(text, sizeof(text), "%u %llu %u", env_prox_n, (unsigned long long)env_prox_time, env_prox_near);
	} else {
		snprintf(text, sizeof(text), "%u %llu %d %d %d", env_mag_n, (unsigned long long)env_mag_time, env_mag_nt[0],
		    env_mag_nt[1], env_mag_nt[2]);
	}
	lck_mtx_unlock(&see_lock);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

/* hw.sensors.prox_hid and .mag_hid as bits (SEE_ENV_PROX, SEE_ENV_MAG): wanted by adsp_see_env, and the DSP's service is up (see_lock held) */
static uint32_t
see_flags_now(void)
{
	uint32_t flags = 0;

	if (see.state == SEE_RUNNING) {
		if (see.slot[4].configured) {
			flags |= fix.see_env & SEE_ENV_PROX;
		}
		if (see.slot[2].configured) {
			flags |= fix.see_env & SEE_ENV_MAG;
		}
	}
	return flags;
}

/* hw.sensors.prox_hid and .mag_hid: 1 while that sensor is asked for, wanted by adsp_see_env, and the DSP's service is up */
static int
sysctl_env_flag SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	int on;

	lck_mtx_lock(&see_lock);
	on = (see_flags_now() & (uint32_t)arg2) != 0;
	lck_mtx_unlock(&see_lock);
	return SYSCTL_OUT(req, &on, sizeof(on));
}

/* The flags as the threads look at them: where the DSP's service comes or goes, or answers, a change is said (see_lock held). */
static uint32_t see_flags_said;

static void
see_flags_check(void)
{
	uint32_t now = see_flags_now();

	if (now != see_flags_said) {
		see_flags_said = now;
		hakios_sense_kick();
	}
}

SYSCTL_DECL(_hw_sensors);
SYSCTL_PROC(_hw_sensors, OID_AUTO, als, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, &env_als_n, 0, sysctl_env_text, "A",
    "the DSP's light sensor's latest reading: its number, the time (mach_absolute_time), thousandths of a lux");
SYSCTL_PROC(_hw_sensors, OID_AUTO, prox, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, &env_prox_n, 0, sysctl_env_text, "A",
    "the DSP's proximity sensor's latest change: its number, the time (mach_absolute_time), 1 near, 0 far");
SYSCTL_PROC(_hw_sensors, OID_AUTO, mag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, &env_mag_n, 0, sysctl_env_text, "A",
    "the DSP's magnetometer's latest sample: its number, the time (mach_absolute_time), x y z in nano-tesla on Darwin's axes");
SYSCTL_PROC(_hw_sensors, OID_AUTO, prox_hid, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, SEE_ENV_PROX, sysctl_env_flag, "I",
    "1 while backboardd's library is to make a proximity service from hw.sensors.prox (adsp_see_env bit 1)");
SYSCTL_PROC(_hw_sensors, OID_AUTO, mag_hid, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, SEE_ENV_MAG, sysctl_env_flag, "I",
    "1 while backboardd's library is to make a compass service from hw.sensors.mag (adsp_see_env bit 2)");
SYSCTL_UINT(_hw_sensors, OID_AUTO, mag_fit, CTLFLAG_RD | CTLFLAG_LOCKED, &fix.see_mag_fit, 0,
    "1 while the compass finds the magnetometer's offset by a sphere fit before it gives a heading (adsp_see_mag_fit)");

/* (the motion state's: a spin lock's stores; the link's thread never waits for Darwin's side) */
static void
see_hid_push(__unused void *context, const int32_t mg[3], const int32_t *rate, bool publish)
{
	hakios_motion_push(mg, rate, publish);
}

/* Every sensor event that parses, from the link's thread with see_lock held. */
static void
see_sink(__unused void *context, unsigned slot, const struct see_sample *sample, __unused uint64_t timestamp)
{
	if (fix.see_env != 0) {
		see_env_sample(&see_env, slot, sample, now_us());
	}
	if (fix.see_hid != 0) {
		see_hid_sample(&see_hid, slot, sample, now_us());
	}
	if (!see_hid_told && see_hid.put_out != 0) {
		see_hid_told = true;
		printf("adsp: see: the first sample is given to Darwin (adsp_see_hid=%u); its orientation, samples and rates are in imu.c's "
		    "lines, \"imu: ...\"\n", fix.see_hid);
	}
}

static int
see_out(__unused void *context, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length)
{
	return qrtr_out_packet(QRTR_DATA, QRTR_PORT_SEE, node, port, data, length);
}

/* (the link is taken up: a client with nothing known, waiting for the service) */
static void
adsp_see_prepare(void)
{
	if (fix.see == 0) {
		return;
	}
	lck_mtx_lock(&see_lock);
	see_init(&see, fix.see, fix.see_rate, fix.see_types, fix.see_stream, fix.see_log, fix.see_stats, see_out, NULL);
	see.als_hz = fix.see_als_hz > 50 ? 50 : fix.see_als_hz;
	see_seen = 0;
	if (fix.see_hid != 0) {
		see_hid_init(&see_hid, fix.see_hid_ms, fix.see_hid_flip & 7, see_hid_push, NULL);
	}
	if (fix.see_env != 0) {
		see_env_init(&see_env, fix.see_env, fix.see_hid_ms, fix.see_hid_flip & 7, env_als, env_prox, env_mag, NULL);
		see_env.prefer_cal = fix.see_mag_cal != 0;
	}
	if (fix.see_hid != 0 || fix.see_env != 0) {
		see_set_sink(&see, see_sink, NULL);
	}
	lck_mtx_unlock(&see_lock);
}

/* The service has come (NEW_SERVER) or gone (DEL_SERVER, BYE). */
static void
adsp_see_service(uint32_t node, uint32_t port, bool up)
{
	if (fix.see == 0) {
		return;
	}
	lck_mtx_lock(&see_lock);
	if (up) {
		see_dark_applied = false;       /* (a service that has come up starts from scratch: see_dark's state is applied again) */
		see_wake_phase = 0;
		see_server_up(&see, node, port, now_us());
	} else if (see.state == SEE_RUNNING && node == see.node && (port == 0 || port == see.port)) {     /* (port 0: the node's BYE) */
		see_server_down(&see);
	}
	see_flags_check();
	lck_mtx_unlock(&see_lock);
}

static void
adsp_see_datagram(const struct qrtr_header *header, const uint8_t *data, uint32_t length)
{
	char line[100];

	lck_mtx_lock(&see_lock);
	if (see_seen++ < 20) {
		hex_line(line, sizeof(line), data, length);
		printf("adsp: see: a datagram of %u bytes from node %u port %u: %s\n", length, header->from_node, header->from_port, line);
	}
	if (header->from_node == see.node) {          /* (the node of the service: its replies come from its own port) */
		see_input(&see, now_us(), data, length);
	} else if (see.state == SEE_RUNNING && see_seen < 40) {
		printf("adsp: see: that datagram is not from the service's node (%u): from node %u port %u, let go of\n", see.node,
		    header->from_node, header->from_port);
	}
	see_flags_check();
	lck_mtx_unlock(&see_lock);
}

/*
 * The end of the client: the summary, and (if a sensor was configured and the link still carries) the DSP told the client has
 * gone. From the run's end (hakios_adsp_stop, while the DSP still listens) and from the link's end (link_stop).
 */
static void
adsp_see_end(bool tell_dsp)
{
	bool streaming;
	uint32_t node;
	int error = 0;

	if (fix.see == 0) {
		return;
	}
	lck_mtx_lock(&see_lock);
	node = see.node;
	streaming = see_stop(&see);
	see_flags_check();
	if (fix.see_hid != 0 && see_hid.accel_events != 0) {
		printf("adsp: see: for Darwin: %u accelerometer events, %u put out (%u with the gyroscope's rates), %u gyroscope events, %u "
		    "refused as absurd\n", see_hid.accel_events, see_hid.put_out, see_hid.rates_attached, see_hid.gyro_events, see_hid.rejected);
	}
	if (fix.see_env != 0 && (see_env.als_events | see_env.prox_events | see_env.mag_events) != 0) {
		printf("adsp: see: for the phone: light %u events (%u mlx last), proximity %u events, %u changes (%s), magnetometer %u events, "
		    "%u put out, %u refused\n", see_env.als_events, env_als_mlx, see_env.prox_events, see_env.prox_changes,
		    env_prox_near ? "near" : "far", see_env.mag_events, see_env.mag_put_out, see_env.rejected);
	}
	lck_mtx_unlock(&see_lock);
	if (tell_dsp && fix.see_hid != 0) {
		hakios_motion_close();          /* (the run's end: Darwin is given nothing more; what it was told last stands) */
	}
	if (streaming && tell_dsp) {
		struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, QRTR_PORT_SEE } };

		error = qrtr_out_packet(QRTR_DEL_CLIENT, QRTR_PORT_SEE, node, QRTR_CONTROL, &gone, sizeof(gone));
		printf("adsp: see: the DSP is told the client has gone (DEL_CLIENT): %s\n", error == 0 ? "SENT" : "NOT SENT");
	}
}

/*
 * Boot-arg see_dark=1|2 (0 off; 2, batch, the default): the dark screen and the sensor streams. hakios_adsp_dark() (the backlight's call) only
 * sets see_want_dark and kicks the link thread; the link thread (adsp_see_dark_poll(), once per round) does the work, so the backlight
 * call never waits on a send. 1: DEL_CLIENT, as adsp_see_end() sends it (without hakios_motion_close()); on wake the SUIDs are asked for
 * again and each SUID event brings its configuration. 2: the stream configurations are sent again with a batch period of
 * see_dark_batch_ms (default 5000), and the normal ones on wake. The log lines: "see: dark: streams stopped|batched", "see: lit:
 * streams back (N SENT)", and a few seconds later "see: lit: events since wake".
 */

static void
adsp_see_dark_poll(void)
{
	bool want = see_want_dark;
	uint64_t now;
	bool streaming = false;
	uint32_t node = 0, n = 0;

	if (fix.see_dark == 0) {
		return;
	}
	now = now_us();
	lck_mtx_lock(&see_lock);
	if (see.state != SEE_RUNNING) {
		lck_mtx_unlock(&see_lock);
		return;
	}
	if (want != see_dark_applied) {
		if (want && ((see_wake_phase == 1 && now < see_wake_deadline_us) || now - see.began_us < 4000000ull)) {
			lck_mtx_unlock(&see_lock);      /* (the configurations are still going out: dark is applied once they have) */
			return;
		}
		see_wake_phase = 0;
		see_dark_applied = want;
		if (want && fix.see_dark == 1) {
			node = see.node;
			streaming = see.streaming;
			see_streams_dropped(&see);
		} else if (want) {
			n = see_resend_configs(&see, fix.see_dark_batch_ms * 1000u);
		} else if (fix.see_dark == 1) {
			see_restart_streams(&see);
			see_wake_expected = (uint32_t)__builtin_popcount(see.stream_mask);
			see_wake_base = see.configs_sent;
		} else {
			n = see_resend_configs(&see, 0);
			see_wake_expected = n;
			see_wake_base = see.configs_sent - n;
		}
		if (!want) {
			for (unsigned i = 0; i < SEE_TYPES; i++) {
				see_wake_events[i] = see.slot[i].events;
			}
			see_wake_phase = 1;
			see_wake_deadline_us = now + 3000000ull;
		}
		lck_mtx_unlock(&see_lock);
		if (want && fix.see_dark == 1) {
			int error = 1;

			if (streaming) {
				struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, QRTR_PORT_SEE } };

				error = qrtr_out_packet(QRTR_DEL_CLIENT, QRTR_PORT_SEE, node, QRTR_CONTROL, &gone, sizeof(gone));
			}
			printf("adsp: see: dark: streams stopped (see_dark=1; DEL_CLIENT: %s)\n", !streaming ? "nothing was streaming" :
			    error == 0 ? "SENT" : "NOT SENT");
		} else if (want) {
			printf("adsp: see: dark: streams batched (see_dark=2: %u configurations re-sent, batch period %u ms)\n", n,
			    fix.see_dark_batch_ms);
		}
		return;
	}
	if (!want && see_wake_phase == 1 && ((uint32_t)(see.configs_sent - see_wake_base) >= see_wake_expected ||
	    now >= see_wake_deadline_us)) {
		printf("adsp: see: lit: streams back (%u SENT, %u expected)\n", see.configs_sent - see_wake_base, see_wake_expected);
		see_wake_phase = 2;
		see_wake_deadline_us = now + 5000000ull;
	} else if (!want && see_wake_phase == 2 && now >= see_wake_deadline_us) {
		char text[256];
		size_t at = 0;

		text[0] = 0;
		for (unsigned i = 0; i < SEE_TYPES && at < sizeof(text) - 24; i++) {
			if ((see.stream_mask & (1u << i)) != 0) {
				at += (size_t)snprintf(text + at, sizeof(text) - at, " %s=%u", see_type_name[i], see.slot[i].events - see_wake_events[i]);
			}
		}
		printf("adsp: see: lit: events in the 5 s after the streams came back:%s\n", text);
		see_wake_phase = 0;
	}
	lck_mtx_unlock(&see_lock);
}

/* A datagram to one of our ports; true if one is. From the link's thread. */
static bool
qrtr_ours_input(const struct qrtr_header *header, const uint8_t *data, uint32_t length)
{
	char line[100];

	if (header->type == QRTR_DATA && header->to_port == QRTR_PORT_SEE && fix.see != 0) {
		adsp_see_datagram(header, data, length);
		return true;
	}
	if (header->type != QRTR_DATA ||
	    ((header->to_port != QRTR_PORT_LOCATOR || !fix.qmi) && (header->to_port != QRTR_PORT_TFTP || !fix.tftp))) {
		return false;
	}
	if (qrtr_ours_seen++ < 40) {
		hex_line(line, sizeof(line), data, length);
		printf("adsp: qrtr: a datagram of %u bytes from node %u port %#x to our port %#x: %s\n", length, header->from_node,
		    header->from_port, header->to_port, line);
	}
	if (header->to_port == QRTR_PORT_LOCATOR) {
		locator_input(header, data, length);
	} else {
		tftp_input(header, data, length);
	}
	return true;
}

/* What comes in on the channels we open and do nothing else with (glink_ssr, FastRPC): the first of it in the log, then let go of. */
static void
extra_input(unsigned from, const uint8_t *data, uint32_t length)
{
	static uint32_t seen[2];
	char line[100];

	if (seen[from - CHANNEL_SSR]++ < 20) {
		hex_line(line, sizeof(line), data, length);
		printf("adsp: glink: \"%s\": %u bytes from the DSP, not answered: %s\n", glink.channel[from].name, length, line);
	}
}

/* ---- FastRPC: the host's side of the DSP's remote procedure calls (boot-arg adsp_fastrpc) ----------------- */

/*
 * What Android's adsprpc driver does on the channel "fastrpcglink-apps-dsp" (drivers/char/adsprpc.c of the phone's kernel), as far as
 * the DSP's sensor domain is thought to need it: the DSP never sends on this channel by itself. Every message is a call of ours
 * (an "invoke": a handle, a scalars word that says how many in and out buffers, and the address of one piece of memory that holds
 * the argument descriptors and the data), and the DSP answers each with 16 bytes: our context word back, and a result. What
 * the DSP wants of the phone's side (files, the registry) comes as the answer to a call of ours that stays open on purpose, the
 * listener's next2 (handle 3): that answer says what the DSP asks, and the next next2 carries our result of it.
 *
 * The 40 bytes of a message (smq_msg): pid, tid (u32 each), ctx (u64: a number of ours shifted four bits up, the protection
 * domain in the low two: 2 for the sensors'), handle, sc (u32 each), and the memory's address and size (u64 each).
 * The memory (get_args()): per argument a 16-byte descriptor {pointer, length}, then per argument {count of pieces, index of its
 * first page} (two ints), then per argument a page {address, size}, then 16 x u64 of file descriptors and 64 x u32 of CRCs (all
 * zero), and from the next 128 bytes on the data, each argument on 128 bytes, in; the out arguments' room is left in it
 * for the DSP to write into. The DSP reaches it by the address and size in the message and in each argument's page.
 *
 * The memory is ours, behind a stream of the SMMU that board/sound.c sets up with the audio stream's page tables
 * (hakios_audio_dsp_fastrpc_memory()): nothing but these pages can be reached through it.
 */
struct rpc_message {
	uint32_t pid, tid;
	uint64_t ctx;
	uint32_t handle, sc;
	uint64_t page_address, page_size;
};
_Static_assert(sizeof(struct rpc_message) == 40, "smq_msg is 40 bytes");

struct rpc_response {
	uint64_t ctx;
	int32_t retval;
	uint32_t padding;
};
_Static_assert(sizeof(struct rpc_response) == 16, "smq_invoke_rsp is 16 bytes");

struct rpc_arg {
	const void *data;                       /* an in argument: copied; an out argument: ignored */
	uint32_t length;
	bool out;
};

#define RPC_HANDLE_REMOTECTL    0               /* (FASTRPC_STATIC_HANDLE_MISC: the DSP's remotectl, which opens its interfaces by name) */
#define RPC_HANDLE_GROUP        1               /* (FASTRPC_STATIC_HANDLE_PROCESS_GROUP) */
#define RPC_HANDLE_LISTENER     3               /* (FASTRPC_STATIC_HANDLE_LISTENER) */
#define RPC_PD_SENSORS          2u              /* the low two bits of every ctx of the sensors' session (fl->pd) */
#define RPC_SCALARS(method, in, out)    ((uint32_t)(method) << 24 | (uint32_t)(in) << 16 | (uint32_t)(out) << 8)
#define RPC_LISTENER_INIT       RPC_SCALARS(2, 0, 0)
#define RPC_LISTENER_INIT2      RPC_SCALARS(3, 0, 0)
#define RPC_LISTENER_NEXT2      RPC_SCALARS(4, 2, 2)
#define RPC_PID                 700u            /* our "process" for the DSP: the group of the invokes after the attach, and the tgid the attach says */
#define RPC_TID_MAIN            700u            /* the thread of the attach */
#define RPC_TID_LISTENER        701u            /* the listener's thread: its next2 must not share a thread with another call */
#define RPC_ATTACH_TRIES        20              /* the sensor domain may not be there yet: an error is asked again every 500 ms */
#define RPC_NEXT2_BYTES         4096            /* the room for the arguments of a request of the DSP's */
#define RPC_LOUD_CALLS          40              /* the calls (and answers) written to the loader's log; the ones after, to the kernel's */
#define RPC_SAY(loud, ...)      do { if (loud) { tell(__VA_ARGS__); } else { say(__VA_ARGS__); } } while (0)
/*
 *   boot-arg adsp_fastrpc_log=1 (default 0) every call, answer and request of the DSP's, and every file it reads, is said. The errors
 *                   are said either way: the first 5 of each kind, then only counted ("error lines repeated and counted" at the thread's end)
 */
static uint32_t fastrpc_log;
#define RPC_ALIGN(n, a)         (((n) + (a) - 1) & ~((uint32_t)(a) - 1))

static struct {
	uint32_t level;                         /* how far (the boot-arg adsp_fastrpc), as this run of the thread has it */
	volatile bool wanted, runs;
	bool holds;                             /* the memory taken from board/sound.c, not yet given back */
	volatile bool outstanding;              /* a call sent whose answer has not come: the DSP may still write into the memory */
	uintptr_t memory;
	uint64_t dsp;
	uint32_t bytes;
	uint32_t counter;                       /* the calls made: their contexts */
	volatile uint64_t waiting;              /* the context (without the domain's bits) of the call being waited for; 0: none */
	volatile int32_t retval;
	volatile bool answered;
	uint32_t sent, received, requests, loose;
	uint32_t attach_wait_ms;                /* how long the answer to the attach is waited for (a test makes it short) */
	uint32_t attach_retry_ms;
} rpc = { .attach_wait_ms = 30000, .attach_retry_ms = 500 };    /* (30 s: an attach the DSP holds until its sensor domain is up is still taken) */

/* bytes as hex, up to `limit', several lines of 32 bytes each; the first line follows `what' */
static void
rpc_dump(const char *what, const uint8_t *data, uint32_t length, uint32_t limit)
{
	char line[100];

	if (length == 0) {
		return;
	}
	for (uint32_t at = 0; at < length && at < limit; at += 32) {
		uint32_t n = length - at < 32 ? length - at : 32;
		size_t out = 0;

		line[0] = 0;
		for (uint32_t i = 0; i < n && out + 3 < sizeof(line); i++) {
			out += (size_t)snprintf(line + out, sizeof(line) - out, "%02x", data[at + i]);
		}
		tell("adsp: fastrpc: %s %#x: %s\n", what, at, line);
	}
}

/* the same bytes as text, every byte that is not printable shown as a dot: the paths and names in a request are what is looked for */
static void
rpc_text(char *to, size_t size, const uint8_t *data, uint32_t length)
{
	size_t n;

	for (n = 0; n + 1 < size && n < length; n++) {
		to[n] = data[n] >= 0x20 && data[n] <= 0x7e ? (char)data[n] : '.';
	}
	to[n] = 0;
}

/*
 * The memory of a call (get_args()): the descriptors, then the data of the arguments. `offsets' gets each argument's place in
 * the memory. Returns how many bytes of it are used, 0 if the arguments do not fit in `capacity'. `memory' is where we write,
 * `dsp' where the DSP reads the same bytes. Written whole, so the memory's earlier content does not stay in it.
 */
static void
rpc_put(uint8_t *at, uint64_t value, unsigned bytes)
{
	memcpy(at, &value, bytes);      /* (little-endian, as the DSP: the same as the host's) */
}

static uint32_t
rpc_marshal(uint8_t *memory, uint64_t dsp, uint32_t capacity, const struct rpc_arg *args, unsigned count, uint32_t offsets[])
{
	uint32_t meta = 40u * count + 16u * 8u + 64u * 4u, at = RPC_ALIGN(meta, 128);
	uint8_t *descriptors = memory, *list = memory + 16u * count, *pages = memory + 24u * count;

	for (unsigned i = 0; i < count; i++) {
		if (args[i].length != 0) {
			at = RPC_ALIGN(at, 128);
			offsets[i] = at;
			at += args[i].length;
		} else {
			offsets[i] = 0;
		}
		if (at > capacity) {
			return 0;
		}
	}
	bzero(memory, RPC_ALIGN(at, 128));
	for (unsigned i = 0; i < count; i++) {
		uint32_t offset = offsets[i], length = args[i].length;

		rpc_put(descriptors + 16u * i + 8, length, 8);
		rpc_put(list + 8u * i + 4, i, 4);
		if (length == 0) {
			continue;
		}
		/* (the pointer is where the data is in our own address space, as Android's driver gives it: the DSP looks only at its page offset) */
		rpc_put(descriptors + 16u * i, (uint64_t)(uintptr_t)(memory + offset), 8);
		rpc_put(list + 8u * i, 1, 4);
		rpc_put(pages + 16u * i, dsp + (offset & ~0xfffu), 8);
		rpc_put(pages + 16u * i + 8, (uint64_t)(((offset & 0xfffu) + length + 0xfffu) >> 12) << 12, 8);
		if (!args[i].out && args[i].data != NULL) {
			memcpy(memory + offset, args[i].data, length);
		}
	}
	return at;
}

/*
 * One call, and its answer waited for: 0 when it was answered (*retval is the DSP's result), else an error number: ENOTCONN (the
 * link is down), ETIMEDOUT, ECANCELED (the host's side is being stopped). wait_ms 0: for as long as it takes (the listener's
 * next2). The memory of the call is rpc.memory, read again for the out arguments after the answer.
 */
/*
 * boot-arg fastrpc_wake=0 (default 1): the listener polls every 2 ms as before. 1: it waits on rpc_event, fastrpc_poll_ms (default 1000)
 * at most while lit and fastrpc_dark_ms (default 50) while dark; the DSP's request or answer (fastrpc_input), a stop and a link
 * change wake it at once. The lit 10 ms poll was a 100 wakes/s idle tick (savings-1218 polling.md, REPORT.md #15); 10 restores it.
 */
extern volatile uint32_t hakios_screen_dark;    /* backlight.c */
static char rpc_event;
static uint32_t rpc_wake_on = 1, rpc_dark_ms = 50, rpc_lit_ms = 1000;
/*
 * boot-arg dark_pm (bit 0x2 = dsps; default 0, all off; one mask shared by every driver's dark-screen power savings): with the bit set,
 * while dark only, the FastRPC listener waits 250 ms instead of fastrpc_dark_ms, the GLINK thread naps up to 200 ms instead of
 * link_idle_ms, and the battmgr port look is every 8 rounds instead of 4. The values are chosen from the dark flag at each use, so
 * the wake puts the lit ones back with nothing to restore. Sensor streams are not touched.
 */
#define DARK_PM_RPC_MS 250
#define DARK_PM_LINK_MS 200
static volatile bool dark_pm_dsps_on;   /* bit 0x2 of dark_pm is set and the screen is dark */

static int
rpc_invoke(uint32_t handle, uint32_t sc, uint32_t pid, uint32_t tid, const struct rpc_arg *args, unsigned count, uint32_t offsets[],
    uint32_t wait_ms, int32_t *retval)
{
	struct rpc_message message;
	uint32_t used;
	uint64_t ctx;
	char what[100];
	int error;

	used = rpc_marshal((uint8_t *)rpc.memory, rpc.dsp, rpc.bytes, args, count, offsets);
	if (used == 0) {
		tell("adsp: fastrpc: the arguments of a call to handle %u (sc %#x) do not fit the %u bytes of the memory\n", handle, sc, rpc.bytes);
		return ENOMEM;
	}
	hakios_cache_flush(rpc.memory, rpc.memory + RPC_ALIGN(used, 4096));
	hakios_barrier();
	rpc.counter++;
	if ((rpc.counter & 0xfffffu) == 0) {
		rpc.counter++;
	}
	ctx = (uint64_t)(rpc.counter & 0xfffffu) << 4 | RPC_PD_SENSORS;
	message = (struct rpc_message){ pid, tid, ctx, handle, sc, rpc.dsp, RPC_ALIGN(used, 4096) };
	snprintf(what, sizeof(what), "method %u, %u in, %u out", sc >> 24 & 0x1f, sc >> 16 & 0xff, sc >> 8 & 0xff);
	/* (every call in the loader's log up to RPC_LOUD_CALLS, then in the kernel's only: a DSP that asks without end must not flood it) */
	if (fastrpc_log) {
		RPC_SAY(rpc.sent < RPC_LOUD_CALLS, "adsp: fastrpc: > pid %u tid %u ctx %#llx handle %u sc %#x (%s) memory %#llx + %#llx, %u bytes "
		    "used\n", pid, tid, ctx, handle, sc, what, rpc.dsp, message.page_size, used);
	}
	if (fastrpc_log && rpc.sent < RPC_LOUD_CALLS) {
		rpc_dump(">   message", (const uint8_t *)&message, sizeof(message), 48);
	}
	if (fastrpc_log && rpc.sent < 12) {
		rpc_dump(">   memory", (const uint8_t *)rpc.memory, used, 96);
	}
	rpc.answered = false;
	__atomic_store_n(&rpc.waiting, ctx & ~3ull, __ATOMIC_RELEASE);
	rpc.outstanding = true;
	error = glink_send(&glink.channel[CHANNEL_FASTRPC], &message, sizeof(message));
	if (error != 0) {
		__atomic_store_n(&rpc.waiting, 0, __ATOMIC_RELEASE);
		rpc.outstanding = false;
		tell("adsp: fastrpc: the call is NOT SENT (%d)\n", error);
		return error;
	}
	rpc.sent++;
	for (uint32_t waited = 0;; waited++) {
		if (__atomic_load_n(&rpc.answered, __ATOMIC_ACQUIRE)) {
			*retval = rpc.retval;
			rpc.outstanding = false;
			/* (the DSP wrote into the memory's out arguments: not the copy the caches hold) */
			hakios_cache_invalidate(rpc.memory, rpc.memory + RPC_ALIGN(used, 4096));
			hakios_barrier();
			return 0;
		}
		if (!rpc.wanted) {
			error = ECANCELED;
			break;
		}
		if (!glink.up || glink.broken || glink.given_up) {
			error = ENOTCONN;
			break;
		}
		if (wait_ms != 0 && waited >= wait_ms) {
			error = ETIMEDOUT;
			break;
		}
		if (wait_ms == 0 && rpc_wake_on != 0) {
			/* the listener's next2, waiting for the DSP's request: not every 2 ms; the answer wakes it (fastrpc_input) */
			assert_wait_timeout((event_t)&rpc_event, THREAD_UNINT, hakios_screen_dark != 0 ? (dark_pm_dsps_on ? DARK_PM_RPC_MS : rpc_dark_ms) : rpc_lit_ms, NSEC_PER_MSEC);
			if (__atomic_load_n(&rpc.answered, __ATOMIC_ACQUIRE) || !rpc.wanted || !glink.up || glink.broken || glink.given_up) {
				thread_wakeup((event_t)&rpc_event);
			}
			thread_block(THREAD_CONTINUE_NULL);
		} else {
			sleep_ms(wait_ms == 0 ? 2 : 1);
		}
	}
	/* (the answer, if it still comes, is let go of; the memory stays given to the DSP until the thread's end says otherwise) */
	__atomic_store_n(&rpc.waiting, 0, __ATOMIC_RELEASE);
	return error;
}

/* What the DSP sent on the channel (the link's thread): an answer to the call being waited for, or something that was not asked for. */
static void
fastrpc_input(const uint8_t *data, uint32_t length)
{
	struct rpc_response response = { 0 };
	uint64_t waiting = __atomic_load_n(&rpc.waiting, __ATOMIC_ACQUIRE);

	rpc.received++;
	if (length < 12) {
		if (rpc.received <= 200) {
			tell("adsp: fastrpc: < %u bytes, too short for an answer\n", length);
			rpc_dump("<   raw", data, length, 64);
		}
		return;
	}
	memcpy(&response, data, length < sizeof(response) ? length : sizeof(response));
	/* (the answers that are not the one waited for are said, 20 of them; the rest only with that log on) */
	if ((fastrpc_log && rpc.received <= RPC_LOUD_CALLS) || (rpc.loose < 20 && (waiting == 0 || (response.ctx & ~3ull) != waiting))) {
		RPC_SAY(rpc.received <= RPC_LOUD_CALLS || (rpc.loose < 20 && (waiting == 0 || (response.ctx & ~3ull) != waiting)),
		    "adsp: fastrpc: < ctx %#llx result %d (%#x), %u bytes%s\n", response.ctx, response.retval, (uint32_t)response.retval, length,
		    waiting != 0 && (response.ctx & ~3ull) == waiting ? "" : ": NOT THE ANSWER TO THE CALL WAITED FOR");
	}
	if ((length != sizeof(response) && rpc.received <= 200) ||
	    ((fastrpc_log || waiting == 0 || (response.ctx & ~3ull) != waiting) && rpc.loose < 8 && rpc.received <= RPC_LOUD_CALLS)) {
		rpc_dump("<   raw", data, length, 64);
	}
	if (waiting != 0 && (response.ctx & ~3ull) == waiting) {
		rpc.retval = response.retval;
		__atomic_store_n(&rpc.waiting, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&rpc.answered, true, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&rpc_event);
	} else {
		rpc.loose++;
	}
}

/*
 * The memory given back to board/sound.c (the SMMU's mapping goes with its last user): by the thread itself when it ends with no call
 * open, else when the DSP is shut down (the DSP may write into the memory of an open call).
 */
static void
fastrpc_release(bool from_thread)
{
	if (leaving) {
		return;                 /* (a panic's way out: no lock is taken -- the memory is never given to anybody else after it anyway) */
	}
	if (rpc.holds && (from_thread || !rpc.runs)) {
		hakios_audio_dsp_fastrpc_memory_put();
		rpc.holds = false;
		printf("adsp: fastrpc: the memory is given back\n");
	}
}

/* the first of the "request" a listener's next2 answered: what the DSP asks of the phone's side, in the log */
static void
rpc_request_say(uint32_t ctx, uint32_t handle, uint32_t sc, uint32_t length_required, const uint8_t *bytes, uint32_t length)
{
	char text[100];

	rpc.requests++;
	rpc_text(text, sizeof(text), bytes, length);
	if (fastrpc_log && (rpc.requests <= 60 || rpc.requests % 100 == 0)) {
		tell("adsp: fastrpc: REQUEST %u OF THE DSP'S: ctx %#x handle %u sc %#x (method %u, %u in, %u out, handles %u/%u), %u bytes of "
		    "arguments%s: \"%s\"\n", rpc.requests, ctx, handle, sc, sc >> 24 & 0x1f, sc >> 16 & 0xff, sc >> 8 & 0xff, sc >> 4 & 0xf, sc & 0xf,
		    length_required, length_required > length ? " (more than our room)" : "", text);
		rpc_dump("  its arguments at", bytes, length, 160);
	}
}

/*
 * ---- adsp_fastrpc=4: the phone's side of the DSP's sensor domain: its default listener, and the files it reads ----
 *
 * What sscrpcd does (hexagonrpcd's listener, as the sensor domain's disassembly shows it wait for it): remotectl (the static handle
 * 0) opens "adsp_default_listener" (SCALARS(0,2,2): in {name length with its NUL, room for the DSP's error text}, the name; out {handle,
 * nErr (nonzero: the open failed)}, the text) and the method 0 of that handle (no arguments) registers it. Without that the DSP's own threads
 * never get a file: the registry of the sensors (stat of /vendor/etc/sensors/sns_reg_config, then the json files of its config/, and
 * /mnt/vendor/persist/sensors/registry/) waits for ever, and 40 s later the domain's watchdog bites.
 *
 * What the DSP then asks comes in the next2's answer as a call of ours: a handle (0: remotectl, 1: apps_std, the one we give it), the
 * scalars word, and its input buffers packed in the 4096 bytes: per buffer a length (u32), padding to 8 if the length is not 0, the bytes.
 * Our answer to it goes in the next next2: the context back, the result, and the output buffers packed the same way, in its second input
 * argument. The sizes of the output buffers follow from the call (frs_out_sizes()), as QAIC's skeletons have them.
 *
 * The files are the image's, /hakios/dsp (userland/root26-darwin.sh copies firmware/BOARD/dsp there; tools/dsp-files-pull.sh makes it
 * from the phone's Android): the DSP's /vendor is /hakios/dsp/vendor, its /mnt/vendor/persist and /persist are /hakios/dsp/persist,
 * its /sys is /hakios/dsp/sys, and nothing else is there. Only read: through vnode_lookup, vnode_getattr and vn_rdwr, never
 * a create or a write; a write, a mkdir, a remove or a rename is answered with an error (and the path is in the log).
 * (The numbers of apps_std's methods and their shapes -- buffers in and out, the sizes of the words in and out -- are those of the
 * sensor domain's own stub of apps_std (its QAIC method table, read out of the DSP's image): 0 fopen, 2 fflush, 3 fclose, 4 fread,
 * 5 fwrite, 8 ftell, 9 fseek, 10 flen, 19 fopen_with_env, 22 fileExists (one byte out), 23 fsync, 24 fremove, 26 opendir, 27 closedir,
 * 28 readdir (264 bytes out), 29 mkdir, 30 rmdir, 31 stat (96 bytes out), 32 ftrunc, 33 frename; 31 and up go as method 31 with their
 * number as the first word. A file is not held open between the DSP's calls: its slot keeps our path, and each fread looks it up again.)
 */
#define DSP_ROOT                "/hakios/dsp"
#define DSP_FILES               16
#define DSP_NAME                256             /* the longest name of the DSP's with its NUL (names are cut off there: longer ones are refused) */
#define DSP_PATH                (sizeof(DSP_ROOT) + DSP_NAME + 8)
#define DSP_READ_MAX            (32 * 1024)     /* the most of one fread (the memory is 64 KB, with the next2's own 4 KB, and the packed answer) */
#define DSP_PACKED_MAX          (56 * 1024)     /* the most our answer takes, packed */
#define DSP_PRIMARY             1024            /* the room for an answer's first output buffer */
#define DSP_LIST_BYTES          (32 * 1024)     /* a directory's names, NUL-terminated one after the other */
#define DSP_DIR_CHUNK           4096
#define DSP_DIR_CHUNKS          16              /* (at most this many reads of a directory: 64 KB of entries) */
#define DSP_ARGS                8
#define DSP_STAT_BYTES          96
#define DSP_DIRENT_BYTES        264             /* {inode (u32), name[256], eof (u32)} */
#define DSP_HANDLE_REMOTECTL    0
#define DSP_HANDLE_STD          1
#define AEE_EFAILED             2
#define AEE_EBADPARM            14
#define AEE_EUNSUPPORTED        20
#define DSP_ENOENT              AEE_EFAILED     /* (what the DSP is told of a file that is not there) */
#define DSP_EROFS               AEE_EUNSUPPORTED        /* (of a write: the file system is read only) */
#define DSP_SAY(...)            RPC_SAY(rpc.requests <= 150, __VA_ARGS__)
#define DSP_TRACE(...)          do { if (fastrpc_log) { DSP_SAY(__VA_ARGS__); } } while (0)
/* (an error line: each line's first DSP_REPEAT_SAYS are said, the rest only counted, dsp_counted, at the thread's end) */
#define DSP_REPEAT_SAYS         5
static uint32_t dsp_counted;
#define DSP_ERROR(...)          do { static uint32_t error_said; if (error_said < DSP_REPEAT_SAYS) { DSP_SAY(__VA_ARGS__); \
    if (++error_said == DSP_REPEAT_SAYS) { DSP_SAY("adsp: fastrpc: serve: (further lines of this kind are only counted)\n"); } } else { dsp_counted++; } } while (0)
/* (a line that names a file: the same name again, as the last one said at this place, is only counted) */
#define DSP_ERROR_NAMED(name, ...) do { static char said_name[DSP_NAME]; if (strcmp(said_name, (name)) != 0) { \
    strlcpy(said_name, (name), sizeof(said_name)); DSP_SAY(__VA_ARGS__); } else { dsp_counted++; } } while (0)

struct frs_in {
	uint32_t n;
	struct {
		const uint8_t *data;
		uint32_t length;
	} b[DSP_ARGS];
};

static struct {
	struct {
		bool used, dir;
		char path[DSP_PATH];            /* a file: our path of it (looked up again at each read: no vnode is held between calls) */
		uint64_t size, at;
		uint8_t *names;                 /* a directory: its names, read whole at the opendir */
		uint32_t names_length;
	} file[DSP_FILES];
	uint8_t *input, *packed, *primary, *data;       /* the request's bytes (copied from the DSP's memory), the packed answer, the answer's two output buffers */
	uint32_t opens, reads, listings, stats, refused, missing, served;
} frs;

static uint32_t
frs_word(const struct frs_in *in, uint32_t at)
{
	uint32_t word = 0;

	if (in->n > 0 && at + 4 <= in->b[0].length) {
		memcpy(&word, in->b[0].data + at, 4);
	}
	return word;
}

/* A string argument (input buffer n): a printable C string of its own length (the last byte its NUL, none before), at most DSP_NAME bytes. */
static bool
frs_string(const struct frs_in *in, uint32_t n, char *to, size_t room)
{
	const uint8_t *data;
	uint32_t length;

	if (n >= in->n || in->b[n].length == 0 || in->b[n].length > room || in->b[n].data[in->b[n].length - 1] != 0) {
		return false;
	}
	data = in->b[n].data;
	length = in->b[n].length - 1;
	for (uint32_t i = 0; i < length; i++) {
		if (data[i] < 0x20 || data[i] > 0x7e) {
			return false;
		}
	}
	memcpy(to, data, length + 1);
	return true;
}

/* The DSP's path as ours: false if it is not under one of the four places we have (on a component, not just a prefix) or has a "..". */
static bool
frs_map(const char *theirs, char *ours, size_t room)
{
	static const struct {
		const char *from, *to;
	} places[] = {
		{ "/vendor", DSP_ROOT "/vendor" },
		{ "/mnt/vendor/persist", DSP_ROOT "/persist" },
		{ "/persist", DSP_ROOT "/persist" },
		{ "/sys", DSP_ROOT "/sys" },
	};

	for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		size_t n = strlen(places[i].from);
		const char *rest;

		if (strncmp(theirs, places[i].from, n) != 0 || (theirs[n] != 0 && theirs[n] != '/')) {
			continue;
		}
		rest = theirs + n;
		for (const char *p = rest; *p != 0; p++) {
			if (*p == '/' && p[1] == '.' && p[2] == '.' && (p[3] == 0 || p[3] == '/')) {
				return false;
			}
		}
		return (size_t)snprintf(ours, room, "%s%s", places[i].to, rest) < room;
	}
	return false;
}

/* A file or directory by our path, found (held: the caller's vnode_put); 0, or an error number. */
static int
frs_lookup_ours(const char *ours, vnode_t *vp, bool *is_dir)
{
	int error;

	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	*vp = NULLVP;
	error = vnode_lookup(ours, 0, vp, vfs_context_kernel());
	if (error != 0) {
		return error;
	}
	*is_dir = vnode_vtype(*vp) == VDIR;
	if (!*is_dir && vnode_vtype(*vp) != VREG) {
		vnode_put(*vp);
		*vp = NULLVP;
		return ENOENT;
	}
	return 0;
}

/* A file or directory of the DSP's, found (held: the caller's vnode_put); 0, or an error number. */
static int
frs_lookup(const char *theirs, vnode_t *vp, bool *is_dir)
{
	char ours[DSP_PATH];

	if (!frs_map(theirs, ours, sizeof(ours))) {
		return ENOENT;
	}
	return frs_lookup_ours(ours, vp, is_dir);
}

static void
frs_close(uint32_t slot)
{
	if (slot >= DSP_FILES || !frs.file[slot].used) {
		return;
	}
	if (frs.file[slot].names != NULL) {
		kfree_data(frs.file[slot].names, DSP_LIST_BYTES);
	}
	bzero(&frs.file[slot], sizeof(frs.file[slot]));
}

static int
frs_slot(void)
{
	for (int i = 0; i < DSP_FILES; i++) {
		if (!frs.file[i].used) {
			return i;
		}
	}
	return -1;
}

/* the handle the DSP has of an open file: its slot and one (zero stays "no file") */
static bool
frs_handle(uint32_t handle, bool dir, uint32_t *slot)
{
	if (handle == 0 || handle > DSP_FILES || !frs.file[handle - 1].used || frs.file[handle - 1].dir != dir) {
		return false;
	}
	*slot = handle - 1;
	return true;
}

/* A directory's names (not "." and ".."), read whole through the file system's own readdir, into `names'. */
static bool
frs_names(vnode_t dvp, uint8_t *names, uint32_t *length)
{
	vfs_context_t context = vfs_context_kernel();
	char *chunk = kalloc_data(DSP_DIR_CHUNK, Z_WAITOK);
	off_t offset = 0;
	bool ok = true;

	if (chunk == NULL) {
		return false;
	}
	*length = 0;
	for (unsigned rounds = 0; rounds < DSP_DIR_CHUNKS && ok; rounds++) {
		uio_t uio;
		char uio_buf[UIO_SIZEOF(1)];
		int eof = 0, items = 0, error;
		size_t got;

		uio = uio_createwithbuffer(1, offset, UIO_SYSSPACE, UIO_READ, uio_buf, sizeof(uio_buf));
		if (uio == NULL) {
			ok = false;
			break;
		}
		uio_addiov(uio, CAST_USER_ADDR_T(chunk), DSP_DIR_CHUNK);
		error = VNOP_READDIR(dvp, uio, 0, &eof, &items, context);
		if (error != 0) {
			ok = false;
			break;
		}
		got = DSP_DIR_CHUNK - (size_t)uio_resid(uio);
		if (got == 0) {
			break;
		}
		offset = uio_offset(uio);
		for (char *p = chunk; p < chunk + got;) {
			struct dirent *entry = (struct dirent *)(void *)p;

			if (got - (size_t)(p - chunk) < __offsetof(struct dirent, d_name) || entry->d_reclen == 0 ||
			    p + entry->d_reclen > chunk + got) {
				ok = false;
				break;
			}
			p += entry->d_reclen;
			if (entry->d_namlen == 0 || entry->d_namlen >= DSP_NAME - 1 || (entry->d_namlen == 1 && entry->d_name[0] == '.') ||
			    (entry->d_namlen == 2 && entry->d_name[0] == '.' && entry->d_name[1] == '.') ||
			    memchr(entry->d_name, '/', entry->d_namlen) != NULL || memchr(entry->d_name, 0, entry->d_namlen) != NULL) {
				continue;
			}
			if (*length + entry->d_namlen + 1 > DSP_LIST_BYTES) {
				eof = 1;        /* (more names than room: the rest is not told) */
				break;
			}
			memcpy(names + *length, entry->d_name, entry->d_namlen);
			names[*length + entry->d_namlen] = 0;
			*length += entry->d_namlen + 1;
		}
		if (eof) {
			break;
		}
	}
	kfree_data(chunk, DSP_DIR_CHUNK);
	return ok;
}

/* remotectl: open (method 0) one of our interfaces by name, close (1) */
static uint32_t
frs_remotectl(uint32_t method, const struct frs_in *in, uint8_t **out, const uint32_t *out_length)
{
	static const char why[] = "not served";
	char name[DSP_NAME];
	uint32_t pair[2] = { 0, 0 };

	if (method == 1) {
		/* (in {handle, room for the text}; out {nErr}, the text: nothing to say) */
		DSP_TRACE("adsp: fastrpc: serve: remotectl close of handle %u\n", frs_word(in, 0));
		return 0;
	}
	if (method != 0 || !frs_string(in, 1, name, sizeof(name)) || out_length[0] < 8) {
		frs.refused++;
		DSP_ERROR("adsp: fastrpc: serve: remotectl method %u refused (%u buffers in)\n", method, in->n);
		return AEE_EBADPARM;
	}
	if (strcmp(name, "apps_std") == 0) {
		pair[0] = DSP_HANDLE_STD;
		memcpy(out[0], pair, sizeof(pair));
		DSP_TRACE("adsp: fastrpc: serve: remotectl opens \"%s\": handle %u\n", name, pair[0]);
		return 0;
	}
	/*
	 * (any other interface: not ours. As Android's open_mod_table tells a failed dlopen: the call is answered (0), with no handle, nErr
	 * (the second word out) 1, and the error text; a room for the text that is too small is an error of the call itself)
	 */
	frs.refused++;
	DSP_ERROR("adsp: fastrpc: serve: remotectl opens \"%s\": we have no such interface, refused\n", name);
	if (out_length[1] < sizeof(why)) {
		return AEE_EUNSUPPORTED;
	}
	pair[1] = 1;
	memcpy(out[0], pair, sizeof(pair));
	memcpy(out[1], why, sizeof(why));
	return 0;
}

static void
frs_stat_mode(uint8_t *to, bool dir, uint64_t size)
{
	uint32_t mode = dir ? 040555u : 0100444u, links = dir ? 2 : 1;

	bzero(to, DSP_STAT_BYTES);
	memcpy(to + 24, &mode, 4);
	memcpy(to + 28, &links, 4);
	memcpy(to + 40, &size, 8);
}

/* apps_std: the files, read only. `method' is the number in apps_std.idl; the argument layouts are QAIC's: the first input buffer holds the words. */
static uint32_t
frs_apps_std(uint32_t method, const struct frs_in *in, uint8_t **out, const uint32_t *out_length)
{
	char theirs[DSP_NAME], mode[16];
	vnode_t vp = NULLVP;
	uint32_t slot;
	bool is_dir = false;
	int error, index;

	switch (method) {
	case 2:         /* fflush: nothing is ever written */
	case 23:        /* fsync: the same */
		return 0;
	case 3:         /* fclose {fd} */
		if (!frs_handle(frs_word(in, 0), false, &slot)) {
			DSP_ERROR("adsp: fastrpc: serve: fclose of %u: not open\n", frs_word(in, 0));
			return AEE_EBADPARM;
		}
		DSP_TRACE("adsp: fastrpc: serve: fclose %u\n", slot + 1);
		frs_close(slot);
		return 0;
	case 4: {       /* fread {fd, size} -> {read, eof}, the bytes */
		uint32_t size = frs_word(in, 4), n, eof;
		struct vnode_attr attributes;
		vfs_context_t context = vfs_context_kernel();
		int left = 0;

		if (!frs_handle(frs_word(in, 0), false, &slot) || out_length[0] < 8 || out_length[1] < size || size > DSP_READ_MAX) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fread of %u, %u bytes: refused\n", frs_word(in, 0), size);
			return AEE_EBADPARM;
		}
		/* (looked up again, held only for this read; and the size again: the answer never reaches past what is there now) */
		error = frs_lookup_ours(frs.file[slot].path, &vp, &is_dir);
		if (error != 0 || is_dir) {
			if (error == 0) {
				vnode_put(vp);
			}
			DSP_ERROR("adsp: fastrpc: serve: fread of %u: the file is gone (%d)\n", slot + 1, error);
			return AEE_EFAILED;
		}
		VATTR_INIT(&attributes);
		VATTR_WANTED(&attributes, va_data_size);
		if (vnode_getattr(vp, &attributes, context) == 0) {
			frs.file[slot].size = attributes.va_data_size;
		}
		n = frs.file[slot].at >= frs.file[slot].size ? 0 : (uint32_t)MIN((uint64_t)size, frs.file[slot].size - frs.file[slot].at);
		if (n != 0) {
			error = vn_rdwr(UIO_READ, vp, (caddr_t)out[1], (int)n, (off_t)frs.file[slot].at, UIO_SYSSPACE, 0,
			    vfs_context_ucred(context), &left, vfs_context_proc(context));
			if (error != 0 || left < 0 || (uint32_t)left > n) {
				vnode_put(vp);
				DSP_ERROR("adsp: fastrpc: serve: fread of %u: read error %d (%d left)\n", slot + 1, error, left);
				return AEE_EFAILED;
			}
			n -= (uint32_t)left;
		}
		vnode_put(vp);
		frs.file[slot].at += n;
		eof = n < size;
		memcpy(out[0], &n, 4);
		memcpy(out[0] + 4, &eof, 4);
		frs.reads++;
		DSP_TRACE("adsp: fastrpc: serve: fread %u: %u of %u bytes%s\n", slot + 1, n, size, eof ? ", end of file" : "");
		return 0;
	}
	case 8: {       /* ftell {fd} -> {position} */
		uint32_t at;

		if (!frs_handle(frs_word(in, 0), false, &slot) || out_length[0] < 4) {
			DSP_ERROR("adsp: fastrpc: serve: ftell of %u: not open, or no room for the answer\n", frs_word(in, 0));
			return AEE_EBADPARM;
		}
		at = (uint32_t)MIN(frs.file[slot].at, (uint64_t)0x7fffffff);
		memcpy(out[0], &at, 4);
		DSP_TRACE("adsp: fastrpc: serve: ftell %u: %u\n", slot + 1, at);
		return 0;
	}
	case 10: {      /* flen {fd} -> {length} */
		if (!frs_handle(frs_word(in, 0), false, &slot) || out_length[0] < 8) {
			DSP_ERROR("adsp: fastrpc: serve: flen of %u: not open, or no room for the answer\n", frs_word(in, 0));
			return AEE_EBADPARM;
		}
		memcpy(out[0], &frs.file[slot].size, 8);
		DSP_TRACE("adsp: fastrpc: serve: flen %u: %llu\n", slot + 1, frs.file[slot].size);
		return 0;
	}
	case 9: {       /* fseek {fd, offset, whence} */
		int32_t offset = (int32_t)frs_word(in, 4);
		uint32_t whence = frs_word(in, 8);
		int64_t to;

		if (!frs_handle(frs_word(in, 0), false, &slot) || whence > 2) {
			DSP_ERROR("adsp: fastrpc: serve: fseek of %u: not open, or whence %u\n", frs_word(in, 0), whence);
			return AEE_EBADPARM;
		}
		to = (whence == 0 ? 0 : whence == 1 ? (int64_t)frs.file[slot].at : (int64_t)frs.file[slot].size) + offset;
		if (to < 0) {
			DSP_ERROR("adsp: fastrpc: serve: fseek %u: %d from %u is before the start\n", slot + 1, offset, whence);
			return AEE_EBADPARM;
		}
		frs.file[slot].at = (uint64_t)to;
		DSP_TRACE("adsp: fastrpc: serve: fseek %u: %d from %u, now at %lld\n", slot + 1, offset, whence, to);
		return 0;
	}
	case 0:         /* fopen {name length, mode length}, the name, the mode -> {fd} */
	case 19: {      /* fopen_with_env: the variable, the delimiter, the name, the mode -> {fd} */
		uint32_t name_at = method == 0 ? 1 : 3, mode_at = method == 0 ? 2 : 4, fd;
		struct vnode_attr attributes;
		char ours[DSP_PATH];

		if (!frs_string(in, name_at, theirs, sizeof(theirs)) || !frs_string(in, mode_at, mode, sizeof(mode)) || out_length[0] < 4) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fopen with arguments we cannot read, refused\n");
			return AEE_EBADPARM;
		}
		frs.opens++;
		if (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != NULL) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fopen \"%s\" mode \"%s\": WRITE REFUSED (read only)\n", theirs, mode);
			return DSP_EROFS;
		}
		if (mode[0] != 'r') {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fopen \"%s\" mode \"%s\": not a mode\n", theirs, mode);
			return AEE_EBADPARM;
		}
		index = frs_slot();
		if (index < 0) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fopen \"%s\": all %u files are open\n", theirs, DSP_FILES);
			return AEE_EFAILED;
		}
		error = frs_map(theirs, ours, sizeof(ours)) ? frs_lookup_ours(ours, &vp, &is_dir) : ENOENT;
		if (error != 0 || is_dir) {
			if (error == 0) {
				vnode_put(vp);
			}
			frs.missing++;
			DSP_ERROR_NAMED(theirs, "adsp: fastrpc: serve: fopen \"%s\": %s\n", theirs, error != 0 ? "not here" : "a directory");
			return DSP_ENOENT;
		}
		VATTR_INIT(&attributes);
		VATTR_WANTED(&attributes, va_data_size);
		error = vnode_getattr(vp, &attributes, vfs_context_kernel());
		vnode_put(vp);
		if (error != 0) {
			return AEE_EFAILED;
		}
		frs.file[index].used = true;
		frs.file[index].dir = false;
		strlcpy(frs.file[index].path, ours, sizeof(frs.file[index].path));
		frs.file[index].size = attributes.va_data_size;
		frs.file[index].at = 0;
		fd = (uint32_t)index + 1;
		memcpy(out[0], &fd, 4);
		DSP_TRACE("adsp: fastrpc: serve: fopen \"%s\" mode \"%s\": fd %u, %llu bytes\n", theirs, mode, fd, attributes.va_data_size);
		return 0;
	}
	case 26: {      /* opendir {name length}, the name -> {dir (u64)} */
		uint64_t dir;
		uint8_t *names;
		uint32_t length = 0;

		if (!frs_string(in, 1, theirs, sizeof(theirs)) || out_length[0] < 8) {
			frs.refused++;
			return AEE_EBADPARM;
		}
		index = frs_slot();
		if (index < 0) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: opendir \"%s\": all %u files are open\n", theirs, DSP_FILES);
			return AEE_EFAILED;
		}
		error = frs_lookup(theirs, &vp, &is_dir);
		if (error != 0 || !is_dir) {
			if (error == 0) {
				vnode_put(vp);
			}
			frs.missing++;
			DSP_ERROR_NAMED(theirs, "adsp: fastrpc: serve: opendir \"%s\": %s\n", theirs, error != 0 ? "not here" : "not a directory");
			return DSP_ENOENT;
		}
		names = kalloc_data(DSP_LIST_BYTES, Z_WAITOK);
		if (names == NULL || !frs_names(vp, names, &length)) {
			vnode_put(vp);
			if (names != NULL) {
				kfree_data(names, DSP_LIST_BYTES);
			}
			DSP_ERROR("adsp: fastrpc: serve: opendir \"%s\": cannot be read\n", theirs);
			return AEE_EFAILED;
		}
		vnode_put(vp);
		frs.file[index].used = true;
		frs.file[index].dir = true;
		frs.file[index].names = names;
		frs.file[index].names_length = length;
		frs.file[index].at = 0;
		dir = (uint64_t)index + 1;
		memcpy(out[0], &dir, 8);
		frs.listings++;
		DSP_TRACE("adsp: fastrpc: serve: opendir \"%s\": dir %llu, %u bytes of names\n", theirs, dir, length);
		return 0;
	}
	case 27: {      /* closedir {dir (u64)} */
		uint64_t dir = 0;

		if (in->n > 0 && in->b[0].length >= 8) {
			memcpy(&dir, in->b[0].data, 8);
		}
		if (dir == 0 || dir > DSP_FILES || !frs_handle((uint32_t)dir, true, &slot)) {
			DSP_ERROR("adsp: fastrpc: serve: closedir %llu: not open\n", dir);
			return AEE_EBADPARM;
		}
		DSP_TRACE("adsp: fastrpc: serve: closedir %llu\n", dir);
		frs_close(slot);
		return 0;
	}
	case 28: {      /* readdir {dir (u64)} -> {inode, name[256], eof} */
		uint64_t dir = 0;
		uint32_t inode, eof = 0, length;
		const char *name;

		if (in->n > 0 && in->b[0].length >= 8) {
			memcpy(&dir, in->b[0].data, 8);
		}
		if (dir == 0 || dir > DSP_FILES || !frs_handle((uint32_t)dir, true, &slot) || out_length[0] < DSP_DIRENT_BYTES) {
			DSP_ERROR("adsp: fastrpc: serve: readdir %llu: not open, or no room for the answer\n", dir);
			return AEE_EBADPARM;
		}
		bzero(out[0], DSP_DIRENT_BYTES);
		if (frs.file[slot].at >= frs.file[slot].names_length) {
			eof = 1;
			name = "";
		} else {
			name = (const char *)frs.file[slot].names + frs.file[slot].at;
			length = (uint32_t)strnlen(name, frs.file[slot].names_length - (uint32_t)frs.file[slot].at);
			memcpy(out[0] + 4, name, length);       /* (DIRENT's name[255]: names of at most 254 bytes, frs_names) */
			frs.file[slot].at += length + 1;
			inode = (uint32_t)frs.file[slot].at;
			memcpy(out[0], &inode, 4);
		}
		memcpy(out[0] + 260, &eof, 4);
		DSP_TRACE("adsp: fastrpc: serve: readdir %llu: %s%s%s\n", dir, eof ? "end" : "\"", name, eof ? "" : "\"");
		return 0;
	}
	case 31: {      /* stat {name length}, the name -> {..., mode at 24, links at 28, size at 40, ...} (QAIC's 96 bytes) */
		struct vnode_attr attributes;

		if (!frs_string(in, 1, theirs, sizeof(theirs)) || out_length[0] < DSP_STAT_BYTES) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: stat with a name we cannot read, refused\n");
			return AEE_EBADPARM;
		}
		frs.stats++;
		error = frs_lookup(theirs, &vp, &is_dir);
		if (error != 0) {
			frs.missing++;
			DSP_ERROR_NAMED(theirs, "adsp: fastrpc: serve: stat \"%s\": not here\n", theirs);
			return DSP_ENOENT;
		}
		VATTR_INIT(&attributes);
		VATTR_WANTED(&attributes, va_data_size);
		if (vnode_getattr(vp, &attributes, vfs_context_kernel()) != 0) {
			attributes.va_data_size = 0;
		}
		vnode_put(vp);
		frs_stat_mode(out[0], is_dir, is_dir ? 0 : attributes.va_data_size);
		DSP_TRACE("adsp: fastrpc: serve: stat \"%s\": %s, %llu bytes\n", theirs, is_dir ? "a directory" : "a file", is_dir ? 0ull : attributes.va_data_size);
		return 0;
	}
	case 22: {      /* fileExists {name length}, the name -> {exists (one byte)} */
		uint8_t exists;

		if (!frs_string(in, 1, theirs, sizeof(theirs)) || out_length[0] < 1) {
			frs.refused++;
			DSP_ERROR("adsp: fastrpc: serve: fileExists with a name we cannot read, refused\n");
			return AEE_EBADPARM;
		}
		frs.stats++;
		error = frs_lookup(theirs, &vp, &is_dir);
		if (error == 0) {
			vnode_put(vp);
		} else {
			frs.missing++;
		}
		exists = error == 0;
		out[0][0] = exists;
		DSP_TRACE("adsp: fastrpc: serve: fileExists \"%s\": %s\n", theirs, exists ? "yes" : "not here");
		return 0;
	}
	case 5:         /* fwrite */
	case 24:        /* fremove */
	case 29:        /* mkdir */
	case 30:        /* rmdir */
	case 32:        /* ftrunc */
	case 33:        /* frename */
		frs.refused++;
		if (frs_string(in, 1, theirs, sizeof(theirs))) {
			DSP_ERROR("adsp: fastrpc: serve: apps_std method %u on \"%s\": WRITE REFUSED (read only)\n", method, theirs);
		} else {
			DSP_ERROR("adsp: fastrpc: serve: apps_std method %u: WRITE REFUSED (read only)\n", method);
		}
		return DSP_EROFS;
	default:
		frs.refused++;
		DSP_ERROR("adsp: fastrpc: serve: apps_std method %u (%u buffers in): not served\n", method, in->n);
		return AEE_EUNSUPPORTED;
	}
}

/* The request's input buffers as the DSP packed them {length, to 8, the bytes}: false if one does not fit the bytes there are. */
static bool
frs_unpack(const uint8_t *data, uint32_t length, uint32_t count, struct frs_in *in)
{
	uint64_t at = 0;

	in->n = 0;
	if (count > DSP_ARGS) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t n;

		if (at + 4 > length) {
			return false;
		}
		memcpy(&n, data + at, 4);
		at += 4;
		if (n != 0) {
			at = (at + 7) & ~7ull;
		}
		if (at + n > length) {
			return false;
		}
		in->b[i].data = data + at;
		in->b[i].length = n;
		at += n;
		in->n++;
	}
	return true;
}

/* Our answer's output buffers, packed the same way into `to' (room bytes): the length, 0 if they do not fit. */
static uint32_t
frs_pack(uint8_t *to, uint32_t room, uint8_t *const *out, const uint32_t *out_length, uint32_t count)
{
	uint64_t at = 0;

	for (uint32_t i = 0; i < count; i++) {
		if (at + 4 + 8 + out_length[i] > room) {
			return 0;
		}
		memcpy(to + at, &out_length[i], 4);
		at += 4;
		if (out_length[i] != 0) {
			uint64_t aligned = (at + 7) & ~7ull;

			bzero(to + at, aligned - at);
			at = aligned;
			memcpy(to + at, out[i], out_length[i]);
			at += out_length[i];
		}
	}
	return (uint32_t)at;
}

/* The sizes of the output buffers of a call (the skeleton's QAIC layout: the first output the words, the others sequences whose lengths come in the words). */
static bool
frs_out_sizes(uint32_t handle, uint32_t method, const struct frs_in *in, uint32_t count, uint32_t *sizes)
{
	bzero(sizes, sizeof(uint32_t) * DSP_ARGS);
	if (count > 2) {
		return false;
	}
	if (handle == DSP_HANDLE_REMOTECTL && method == 0 && count == 2) {      /* open: {handle, nErr}, the error text */
		sizes[0] = 8;
		sizes[1] = frs_word(in, 4);
	} else if (handle == DSP_HANDLE_REMOTECTL && method == 1 && count == 2) {       /* close: {nErr}, the error text */
		sizes[0] = 4;
		sizes[1] = frs_word(in, 4);
	} else if (handle == DSP_HANDLE_STD && method == 4 && count == 2) {     /* fread: {read, eof}, the bytes */
		sizes[0] = 8;
		sizes[1] = frs_word(in, 4);
	} else if (handle == DSP_HANDLE_STD && count == 1 && (method == 0 || method == 19 || method == 8)) {
		sizes[0] = 4;
	} else if (handle == DSP_HANDLE_STD && count == 1 && (method == 26 || method == 10)) {
		sizes[0] = 8;
	} else if (handle == DSP_HANDLE_STD && method == 22 && count == 1) {     /* fileExists: {exists}, one byte */
		sizes[0] = 1;
	} else if (handle == DSP_HANDLE_STD && method == 28 && count == 1) {
		sizes[0] = DSP_DIRENT_BYTES;
	} else if (handle == DSP_HANDLE_STD && method == 31 && count == 1) {
		sizes[0] = DSP_STAT_BYTES;
	} else if (count != 0) {
		return false;
	}
	return true;
}

/*
 * One request of the DSP's, answered: the result (what the next next2 carries), and the output buffers packed into frs.packed
 * (*packed_length bytes of it). `bytes' are the request's input buffers as the DSP packed them (`length' of them, at most the room
 * we gave it), in frs.input.
 */
static int32_t
frs_serve(uint32_t handle, uint32_t sc, uint32_t length, uint32_t *packed_length)
{
	uint32_t sizes[DSP_ARGS], method = sc >> 24 & 0x1f, count_in = sc >> 16 & 0xff, count_out = sc >> 8 & 0xff;
	uint8_t *out[DSP_ARGS] = { frs.primary, frs.data };
	struct frs_in in;
	int32_t result;

	*packed_length = 0;
	frs.served++;
	if ((sc & 0xff) != 0 || !frs_unpack(frs.input, length, count_in, &in)) {
		frs.refused++;
		DSP_ERROR("adsp: fastrpc: serve: handle %u sc %#x: arguments that do not fit the %u bytes (or DMA handles): refused\n", handle, sc,
		    length);
		return AEE_EBADPARM;
	}
	if (method == 31 && in.n > 0 && in.b[0].length >= 4) {
		/* (an extended method: its number is the first word, the method's own words follow it) */
		memcpy(&method, in.b[0].data, 4);
		in.b[0].data += 4;
		in.b[0].length -= 4;
	}
	if (handle == DSP_HANDLE_STD && (method == 5 || method == 24 || method == 29 || method == 30 || method == 32 || method == 33)) {
		/* (a write: refused, with every output empty; the DSP reads none of them with an error) */
		static uint8_t none[1];
		uint32_t empty[DSP_ARGS] = { 0 };
		uint8_t *nothing[DSP_ARGS] = { none, none, none, none, none, none, none, none };

		if (count_out <= DSP_ARGS) {
			result = (int32_t)frs_apps_std(method, &in, nothing, empty);
			*packed_length = frs_pack(frs.packed, DSP_PACKED_MAX, nothing, empty, count_out);
			return result;
		}
	}
	if ((handle != DSP_HANDLE_REMOTECTL && handle != DSP_HANDLE_STD) || !frs_out_sizes(handle, method, &in, count_out, sizes)) {
		frs.refused++;
		DSP_ERROR("adsp: fastrpc: serve: handle %u method %u (sc %#x, %u in, %u out): not served\n", handle, method, sc, count_in, count_out);
		return AEE_EUNSUPPORTED;
	}
	if (sizes[0] > DSP_PRIMARY || sizes[1] > DSP_READ_MAX) {
		frs.refused++;
		DSP_ERROR("adsp: fastrpc: serve: handle %u method %u asks for answers of %u and %u bytes: more than our %u and %u, refused\n", handle,
		    method, sizes[0], sizes[1], DSP_PRIMARY, DSP_READ_MAX);
		return AEE_EBADPARM;
	}
	bzero(frs.primary, DSP_PRIMARY);
	bzero(frs.data, sizes[1]);
	result = (int32_t)(handle == DSP_HANDLE_REMOTECTL ? frs_remotectl(method, &in, out, sizes) : frs_apps_std(method, &in, out, sizes));
	if (result == 0) {
		*packed_length = frs_pack(frs.packed, DSP_PACKED_MAX, out, sizes, count_out);
		if (*packed_length == 0 && count_out != 0) {
			DSP_ERROR("adsp: fastrpc: serve: the answer of handle %u method %u does not fit: refused\n", handle, method);
			return AEE_EBADPARM;
		}
	}
	return result;
}

static bool
frs_buffers_get(void)
{
	frs.input = kalloc_data(RPC_NEXT2_BYTES, Z_WAITOK | Z_ZERO);
	frs.packed = kalloc_data(DSP_PACKED_MAX, Z_WAITOK | Z_ZERO);
	frs.primary = kalloc_data(DSP_PRIMARY, Z_WAITOK | Z_ZERO);
	frs.data = kalloc_data(DSP_READ_MAX, Z_WAITOK | Z_ZERO);
	return frs.input != NULL && frs.packed != NULL && frs.primary != NULL && frs.data != NULL;
}

/* every file closed, the buffers given back (the thread's end; at any level) */
static void
frs_shutdown(void)
{
	for (uint32_t i = 0; i < DSP_FILES; i++) {
		frs_close(i);
	}
	if (frs.input != NULL) {
		kfree_data(frs.input, RPC_NEXT2_BYTES);
	}
	if (frs.packed != NULL) {
		kfree_data(frs.packed, DSP_PACKED_MAX);
	}
	if (frs.primary != NULL) {
		kfree_data(frs.primary, DSP_PRIMARY);
	}
	if (frs.data != NULL) {
		kfree_data(frs.data, DSP_READ_MAX);
	}
	frs.input = frs.packed = frs.primary = frs.data = NULL;
}

/*
 * Step 2b (level 4): the default listener registered, as sscrpcd does: remotectl (handle 0) opens "adsp_default_listener" (the
 * thread of the attach, pid and tid 700), then method 0 of the handle it gives. False if the DSP cannot be reached (the thread ends);
 * a refusal is said, and the next steps go on (the log then shows what the domain does without it).
 */
static bool
frs_register(uint32_t offsets[])
{
	static const char name[] = "adsp_default_listener";
	uint32_t in0[2] = { sizeof(name), 256 }, out0[2];
	struct rpc_arg args[4] = {
		{ in0, sizeof(in0), false }, { name, sizeof(name), false }, { NULL, sizeof(out0), true }, { NULL, 256, true }
	};
	char text[100];
	int32_t retval = 0;
	int error;

	error = rpc_invoke(RPC_HANDLE_REMOTECTL, RPC_SCALARS(0, 2, 2), RPC_PID, RPC_TID_MAIN, args, 4, offsets, 5000, &retval);
	if (error != 0) {
		tell("adsp: fastrpc: THE DEFAULT LISTENER'S OPEN GOT NO ANSWER (error %d)\n", error);
		hakios_audio_dsp_memory_faults();
		return false;
	}
	memcpy(out0, (const uint8_t *)rpc.memory + offsets[2], sizeof(out0));
	rpc_text(text, sizeof(text), (const uint8_t *)rpc.memory + offsets[3], (uint32_t)strnlen((const char *)rpc.memory + offsets[3], 256));
	tell("adsp: fastrpc: remotectl open \"%s\": result %d (%#x), handle %u, nErr %u, dlerror \"%s\"\n", name, retval, (uint32_t)retval,
	    out0[0], out0[1], text);
	if (retval != 0 || out0[1] != 0) {
		tell("adsp: fastrpc: THE DEFAULT LISTENER IS NOT OPENED: the DSP's own threads will get no file\n");
		return true;
	}
	error = rpc_invoke(out0[0], RPC_SCALARS(0, 0, 0), RPC_PID, RPC_TID_MAIN, NULL, 0, offsets, 5000, &retval);
	if (error != 0) {
		tell("adsp: fastrpc: THE DEFAULT LISTENER'S REGISTER GOT NO ANSWER (error %d)\n", error);
		hakios_audio_dsp_memory_faults();
		return false;
	}
	tell("adsp: fastrpc: the default listener (handle %u) registered: result %d (%#x)%s\n", out0[0], retval, (uint32_t)retval,
	    retval == 0 ? "" : ": REFUSED");
	return true;
}

static void
fastrpc_thread(__unused void *parameter, __unused wait_result_t result)
{
	PE_parse_boot_argn("fastrpc_wake", &rpc_wake_on, sizeof(rpc_wake_on));
	PE_parse_boot_argn("adsp_fastrpc_log", &fastrpc_log, sizeof(fastrpc_log));
	PE_parse_boot_argn("fastrpc_dark_ms", &rpc_dark_ms, sizeof(rpc_dark_ms));
	PE_parse_boot_argn("fastrpc_poll_ms", &rpc_lit_ms, sizeof(rpc_lit_ms));
	hakios_thread_prefer_e(HK_E_ADSP, "adsp fastrpc");
	uint32_t offsets[4], tgid = RPC_PID;
	int32_t retval = 0;
	uint64_t began = now_us();
	bool attached = false, failed = false;
	int error = 0;

	printf("adsp: fastrpc: THE THREAD BEGINS, level %u\n", rpc.level);
	for (unsigned waited = 0; waited < 30000 && rpc.wanted && glink.up && !glink.channel[CHANNEL_FASTRPC].open; waited++) {
		sleep_ms(1);
	}
	if (!rpc.wanted || !glink.channel[CHANNEL_FASTRPC].open) {
		tell("adsp: fastrpc: THE DSP HAS NOT OPENED THE CHANNEL \"%s\" (%llu ms): nothing is done\n", glink.channel[CHANNEL_FASTRPC].name,
		    (now_us() - began) / 1000);
		goto out;
	}
	tell("adsp: fastrpc: the channel is open (%llu ms after the thread began, %llu.%03llu s after the kernel's start): "
	    "memory for the messages is asked of the sound's SMMU context\n", (now_us() - began) / 1000, now_us() / 1000000, now_us() / 1000 % 1000);
	if (!hakios_audio_dsp_fastrpc_memory(&rpc.memory, &rpc.dsp, &rpc.bytes)) {
		tell("adsp: fastrpc: NO MEMORY THE DSP CAN REACH: FastRPC is not done (the audio goes on)\n");
		goto out;
	}
	rpc.holds = true;
	tell("adsp: fastrpc: %u KB of ours at %#lx, the DSP's address for it %#llx\n", rpc.bytes / 1024, rpc.memory, rpc.dsp);

	/* step 1: the attach to the sensor domain: handle 1, one in argument, our process id, in the memory's first page */
	for (unsigned tries = 0; tries < RPC_ATTACH_TRIES && !attached && !failed; tries++) {
		struct rpc_arg tgid_arg = { &tgid, sizeof(tgid), false };

		error = rpc_invoke(RPC_HANDLE_GROUP, RPC_SCALARS(0, 1, 0), 0, RPC_TID_MAIN, &tgid_arg, 1, offsets, rpc.attach_wait_ms, &retval);
		if (error != 0) {
			tell("adsp: fastrpc: THE ATTACH GOT NO ANSWER (error %d, %llu ms after the thread began): what the SMMU has refused follows\n",
			    error, (now_us() - began) / 1000);
			hakios_audio_dsp_memory_faults();
			failed = true;
		} else if (retval == 0) {
			attached = true;
		} else {
			tell("adsp: fastrpc: the attach is answered with the error %#x: %s\n", (uint32_t)retval, tries + 1 < RPC_ATTACH_TRIES ?
			    "asked again (the sensor domain may not be up yet)" : "given up");
			sleep_ms(rpc.attach_retry_ms);
		}
	}
	if (!attached) {
		tell("adsp: fastrpc: NOT ATTACHED: FastRPC is stopped (the audio goes on)\n");
		goto out;
	}
	tell("adsp: fastrpc: ATTACHED to the sensor domain (%llu ms after the thread began, %llu.%03llu s after the kernel's start)\n",
	    (now_us() - began) / 1000, now_us() / 1000000, now_us() / 1000 % 1000);
	if (rpc.level < 2) {
		goto out;
	}
	/* step 1b (level 4): the default listener registered, which the DSP's sensor domain waits for before it asks for any file */
	if (rpc.level >= 4 && !frs_register(offsets)) {
		goto out;
	}

	/*
	 * step 2: the listener's initialiser, as Android's libadsprpc (listener_android.c) does it: init2 (method 3: the interface's order is
	 * next_invoke, invoke_get_in_bufs, init, init2, next2, get_in_bufs2), and the old init (method 2) only if init2 fails -- init is the
	 * older protocol's, which Android does not start beside the next2 loop
	 */
	for (unsigned n = 0; n < 2 && rpc.wanted && !failed; n++) {
		uint32_t sc = n == 0 ? RPC_LISTENER_INIT2 : RPC_LISTENER_INIT;

		error = rpc_invoke(RPC_HANDLE_LISTENER, sc, RPC_PID, RPC_TID_LISTENER, NULL, 0, offsets, 5000, &retval);
		if (error != 0) {
			tell("adsp: fastrpc: THE LISTENER'S %s GOT NO ANSWER (error %d)\n", n == 0 ? "init2" : "init", error);
			hakios_audio_dsp_memory_faults();
			failed = true;
		} else {
			tell("adsp: fastrpc: the listener's %s (sc %#x) is answered with %d (%#x)%s\n", n == 0 ? "init2" : "init", sc, retval,
			    (uint32_t)retval, n == 0 && retval != 0 ? ": the old init is tried" : "");
			if (retval == 0) {
				break;
			}
		}
	}
	if (failed || rpc.level < 3) {
		goto out;
	}

	/*
	 * step 3: the listener's next2, for as long as the thread is wanted: what comes back is a request of the DSP's, answered with an error
	 * (level 3), or served (level 4: frs_serve(); its answer is the second input argument of the next next2)
	 */
	if (rpc.level >= 4 && !frs_buffers_get()) {
		tell("adsp: fastrpc: no memory for the DSP's requests: they are not served\n");
		goto out;
	}
	{
		uint32_t previous_ctx = 0, previous_length = 0;
		int32_t previous_result = -1;
		unsigned bad = 0;

		tell("adsp: fastrpc: the listener's next2 begins: it stays open until the DSP has a request%s\n",
		    rpc.level >= 4 ? " (and is served)" : "");
		while (rpc.wanted && !failed) {
			uint32_t first[4] = { previous_ctx, (uint32_t)previous_result, previous_length, RPC_NEXT2_BYTES };
			struct rpc_arg args[4] = {
				{ first, sizeof(first), false }, { frs.packed, previous_length, false }, { NULL, 16, true }, { NULL, RPC_NEXT2_BYTES, true }
			};
			uint32_t answer[4], request_bytes;
			const uint8_t *buffer;

			error = rpc_invoke(RPC_HANDLE_LISTENER, RPC_LISTENER_NEXT2, RPC_PID, RPC_TID_LISTENER, args, 4, offsets, 0, &retval);
			if (error != 0) {
				if (error != ECANCELED) {
					tell("adsp: fastrpc: the listener's next2 ends with error %d\n", error);
				}
				failed = true;
				break;
			}
			if (retval != 0) {
				tell("adsp: fastrpc: the listener's next2 is answered with the error %#x (%u in a row)\n", (uint32_t)retval, ++bad);
				if (bad >= 5) {
					tell("adsp: fastrpc: the listener gives up\n");
					failed = true;
					break;
				}
				previous_ctx = 0;
				previous_result = -1;
				previous_length = 0;
				sleep_ms(1000);
				continue;
			}
			bad = 0;
			memcpy(answer, (const uint8_t *)rpc.memory + offsets[2], sizeof(answer));
			buffer = (const uint8_t *)rpc.memory + offsets[3];
			request_bytes = answer[3];
			rpc_request_say(answer[0], answer[1], answer[2], request_bytes, buffer, request_bytes < RPC_NEXT2_BYTES ? request_bytes : RPC_NEXT2_BYTES);
			/* (level 3: what the DSP asked of us is not done: it is told it failed, so that it goes on, and the next next2 carries that) */
			previous_ctx = answer[0];
			previous_result = (int32_t)fix.fastrpc_error;
			previous_length = 0;
			if (rpc.level >= 4 && answer[0] != 0) {
				if (request_bytes > RPC_NEXT2_BYTES) {
					tell("adsp: fastrpc: serve: a request of %u bytes of arguments, more than our %u: refused\n", request_bytes,
					    RPC_NEXT2_BYTES);
					previous_result = AEE_EBADPARM;
				} else {
					memcpy(frs.input, buffer, request_bytes);
					previous_result = frs_serve(answer[1], answer[2], request_bytes, &previous_length);
					DSP_TRACE("adsp: fastrpc: serve: request ctx %#x answered %d (%#x), %u bytes of results go in the next next2\n", answer[0],
					    previous_result, (uint32_t)previous_result, previous_length);
				}
			}
			if (answer[0] == 0) {
				/* (an answer with no request in it: the next call goes as the first one did) */
				previous_result = -1;
			}
		}
	}

out:
	if (rpc.level >= 4) {
		tell("adsp: fastrpc: served: %u requests, %u files opened, %u reads, %u directories, %u stats, %u not there, %u refused\n", frs.served,
		    frs.opens, frs.reads, frs.listings, frs.stats, frs.missing, frs.refused);
	}
	frs_shutdown();                 /* (every file closed, the buffers given back: the DSP reaches none of them, only the SMMU's memory) */
	if (dsp_counted != 0) {
		tell("adsp: fastrpc: %u error lines repeated and counted, not said\n", dsp_counted);
	}
	tell("adsp: fastrpc: THE THREAD ENDS after %llu ms: %u calls sent, %u answers heard, %u requests of the DSP's%s\n", (now_us() - began) / 1000,
	    rpc.sent, rpc.received, rpc.requests, rpc.outstanding ? "; a call is still open, so the memory is not given back before the DSP is shut down" : "");
	if (!rpc.outstanding) {
		fastrpc_release(true);
	}
	rpc.runs = false;
	thread_terminate(current_thread());
}

static void
fastrpc_start(void)
{
	thread_t thread;

	if (fix.fastrpc == 0) {
		return;
	}
	if (rpc.runs) {
		tell("adsp: fastrpc: the thread of the last start has not ended: not started again\n");
		return;
	}
	rpc.level = fix.fastrpc;
	rpc.wanted = true;
	rpc.runs = true;
	rpc.outstanding = false;
	rpc.waiting = 0;
	rpc.answered = false;
	rpc.counter = rpc.sent = rpc.received = rpc.requests = rpc.loose = 0;
	if (kernel_thread_start(fastrpc_thread, NULL, &thread) != KERN_SUCCESS) {
		rpc.runs = rpc.wanted = false;
		tell("adsp: fastrpc: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

static void
fastrpc_stop(void)
{
	if (!rpc.runs) {
		return;
	}
	rpc.wanted = false;
	thread_wakeup((event_t)&rpc_event);
	for (unsigned ms = 0; ms < 3000 && rpc.runs; ms++) {
		sleep_ms(1);
	}
	if (rpc.runs) {
		tell("adsp: fastrpc: THE THREAD DOES NOT END\n");
	}
}

static void
qrtr_control(const struct qrtr_header *header, const struct qrtr_control *control)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };
	int found = -1, error;
	uint32_t opening;

	switch (control->command) {
	case QRTR_HELLO:
		/*
		 * (answered once each time the channel is opened: two that answer every hello never end. A DSP that closes
		 * "IPCRTR" and opens it again starts its router afresh on it, says hello again, and until ours comes back
		 * takes us for a node that is not there -- tells nothing, answers nothing -- as on the first opening)
		 */
		qrtr_hellos++;
		lck_mtx_lock(&glink_lock);
		opening = glink.channel[CHANNEL_QRTR].openings;
		lck_mtx_unlock(&glink_lock);
		if (opening == qrtr_hello_answered) {
			break;
		}
		qrtr_hello_answered = opening;
		error = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header->from_node, QRTR_CONTROL, &hello, sizeof(hello));
		printf("adsp: qrtr: HELLO FROM NODE %u; ours to it: %s\n", header->from_node, error == 0 ? "SENT" : "NOT SENT");
		/* (a node tells the one it has said hello to of its own services at once: Linux's ns.c, announce_servers()) */
		if (error == 0) {
			qrtr_announce(header->from_node, QRTR_CONTROL, 0, 0);
		}
		break;
	case QRTR_NEW_SERVER:
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = control->words[0];
			qrtr_servers[found].instance = control->words[1];
			qrtr_servers[found].node = control->words[2];
			qrtr_servers[found].port = control->words[3];
		}
		printf("adsp: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u\n", control->words[0],
		    control->words[0], control->words[1] & 0xff, control->words[1] >> 8, control->words[2], control->words[3]);
		if (control->words[0] == SEE_SERVICE) {
			adsp_see_service(control->words[2], control->words[3], true);
		}
		break;
	case QRTR_DEL_SERVER:
		printf("adsp: qrtr: service %u at node %u port %u has gone\n", control->words[0], control->words[2], control->words[3]);
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				qrtr_servers[i].there = false;
			}
		}
		if (control->words[0] == SEE_SERVICE) {
			adsp_see_service(control->words[2], control->words[3], false);
		}
		break;
	case QRTR_NEW_LOOKUP:
		/*
		 * the DSP looks for a service (a protection domain's locator, say): the ones of ours that match are told it, to the
		 * port it looked from (ns.c, lookup_notify()); nothing is said for the others, as Linux says nothing
		 */
		if (qrtr_lookups++ < 16) {
			printf("adsp: qrtr: the DSP looks for service %u (%#x), instance %u: %s\n", control->words[0], control->words[0],
			    control->words[1], fix.qmi || fix.tftp ? "the ones of ours that fit are told" : "nobody here offers it");
		}
		qrtr_announce(header->from_node, header->from_port, control->words[0], control->words[1]);
		break;
	case QRTR_BYE:
		printf("adsp: qrtr: BYE from node %u\n", header->from_node);
		bzero(qrtr_servers, sizeof(qrtr_servers));
		adsp_see_service(header->from_node, 0, false);
		break;
	default:
		break;
	}
}

static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	uint32_t at;

	switch (qrtr_frame(data, length, &header, &at)) {
	case QRTR_FRAME_NO_DATAGRAM:
		printf("adsp: qrtr: %u bytes that are no datagram (they begin %#x)\n", length, length ? data[0] : 0);
		return;
	case QRTR_FRAME_SIZE_WRONG:
		printf("adsp: qrtr: a datagram of %u bytes in a message of %u: dropped\n", header.size, length);
		return;
	case QRTR_FRAME_OK:
		break;
	}
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;
	}
	if (header.confirm) {
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(&header, &control);
		return;
	}
	if (qrtr_ours_input(&header, data + at, header.size)) {
		return;
	}
	printf("adsp: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n", header.size,
	    header.from_node, header.from_port, header.to_port);
}

/* ---- APR: the audio services' protocol, on the channel apr_audio_svc ------------------------------------- */

/*
 * What Android's audio drivers say to the DSP's audio services (Linux: drivers/soc/qcom/apr.c,
 * include/linux/soc/qcom/apr.h; Android's q6core.c): a packet of a header of eight words -- a
 * word of kind, header length and version and the packet's length, who it is from and to (a
 * service, a domain, a port each: we are domain 5, the DSP 4), a token the answer carries back,
 * an opcode -- and what the opcode takes. The DSP's core service (3) answers whether the audio
 * services are up (AVCS_CMD_ADSP_EVENT_GET_STATE, which Android asks again and again after the DSP
 * has started, until the answer is 1) and which services it has and in which versions.
 */
#define APR_DOMAIN_ADSP                 4
#define APR_DOMAIN_APPS                 5
#define APR_SVC_ADSP_CORE               3
#define APR_MSG_TYPE_SEQ_CMD            2
#define APR_HDR_FIELD(type, bytes)      ((uint16_t)((type) << 8 | ((bytes) / 4) << 4))      /* version 0 */
#define APR_BASIC_RSP_RESULT            0x000110e8u
#define AVCS_GET_VERSIONS               0x00012905u
#define AVCS_GET_VERSIONS_RSP           0x00012906u
#define AVCS_CMD_ADSP_EVENT_GET_STATE   0x0001290cu
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE 0x0001290du

struct apr_header {
	uint16_t field, size;
	uint8_t from_service, from_domain;
	uint16_t from_port;
	uint8_t to_service, to_domain;
	uint16_t to_port;
	uint32_t token, opcode;
};

static struct {
	uint32_t opcode, token, length;
	uint32_t words[64];
	bool there;                     /* (written and read with __atomic_*: set after the rest) */
} apr_answer;
static uint32_t apr_in, apr_out, apr_next_token = 1;
static bool audio_up;                   /* the core service has said that the audio services are up (step 11) */
static uint32_t apr_waited_for;         /* the token a question waits for the answer to; 0: none */
static hakios_apr_events_t apr_events; /* the sound's (board/sound.c): what nobody waits for */
static hakios_apr_events_t apr_events_second;  /* the microphones' (board/mic.c) */
static LCK_MTX_DECLARE(apr_lock, &adsp_lock_group);     /* one question at a time */

/* A packet from the DSP's audio services. From the link's thread. */
static void
apr_input(const uint8_t *data, uint32_t length)
{
	struct apr_header header;
	uint32_t header_length, payload;

	if (length < sizeof(header)) {
		printf("adsp: apr: %u bytes, no APR packet\n", length);
		return;
	}
	memcpy(&header, data, sizeof(header));
	header_length = ((header.field >> 4) & 0xf) * 4;
	if (header_length < sizeof(header) || header_length > length || header.size < header_length) {
		printf("adsp: apr: a header of %u bytes in a packet of %u that says it has %u: dropped\n", header_length, length,
		    header.size);
		return;
	}
	payload = (header.size < length ? header.size : length) - header_length;
	apr_in++;
	if (header.token != apr_waited_for || apr_waited_for == 0) {
		hakios_apr_events_t events = apr_events;
		uint32_t words[64];

		bzero(words, sizeof(words));
		memcpy(words, data + header_length, payload < sizeof(words) ? payload : sizeof(words));
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
		events = apr_events_second;
		if (events != NULL && events(header.from_service, header.from_port, header.opcode, header.token, words,
		    payload < sizeof(words) ? payload : sizeof(words))) {
			return;
		}
	}
	if (apr_in <= 40) {
		uint32_t w[4] = { 0, 0, 0, 0 };

		memcpy(w, data + header_length, payload < sizeof(w) ? payload : sizeof(w));
		printf("adsp: apr: < from service %u of domain %u (port %u) to %u of %u (port %u): opcode %#x, token %u, %u bytes: %#x %#x "
		    "%#x %#x\n", header.from_service, header.from_domain, header.from_port, header.to_service, header.to_domain,
		    header.to_port, header.opcode, header.token, payload, w[0], w[1], w[2], w[3]);
	}
	/*
	 * Kept only as the answer to the question waited for: a packet nobody took that came while a question waited (or
	 * after its asker had let go of apr_lock and went on reading apr_answer) is not to stand in for its answer.
	 */
	if (header.token == 0 || header.token != __atomic_load_n(&apr_waited_for, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE)) {
		/* the first answer to the question stands: a second packet with the same token (a basic result after the
		 * command's own) would be written over it while the asker on another core is copying it out */
		return;
	}
	bzero(apr_answer.words, sizeof(apr_answer.words));
	memcpy(apr_answer.words, data + header_length, payload < sizeof(apr_answer.words) ? payload : sizeof(apr_answer.words));
	apr_answer.length = payload;
	apr_answer.opcode = header.opcode;
	apr_answer.token = header.token;
	/* (the words before the flag, for the waiter on another core: released, and acquired there) */
	__atomic_store_n(&apr_answer.there, true, __ATOMIC_RELEASE);
}

/*
 * A command to one of the DSP's services (and its answer waited for, with ms): true when it was
 * sent and, if waited for, answered; the answer is in apr_answer and, if asked for, in *answer.
 * The port is the service's own numbering of what the command is for (ASM: session << 8 | stream).
 */
bool
hakios_adsp_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t ms, struct hakios_apr_answer *answer)
{
	uint8_t packet[sizeof(struct apr_header) + 256];
	struct apr_header *header = (struct apr_header *)packet;
	bool answered = false;
	int error;

	if (length > sizeof(packet) - sizeof(*header) || !glink.channel[CHANNEL_APR].open) {
		return false;
	}
	bzero(packet, sizeof(packet));
	header->field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD, sizeof(*header));
	header->size = (uint16_t)(sizeof(*header) + length);
	header->from_service = service;
	header->from_domain = APR_DOMAIN_APPS;
	header->from_port = port;
	header->to_service = service;
	header->to_domain = APR_DOMAIN_ADSP;
	header->to_port = port;
	header->opcode = opcode;
	if (length != 0) {
		memcpy(packet + sizeof(*header), payload, length);
	}
	if (ms == 0) {
		/* (sent and not waited for: what comes back is the events' handler's) */
		header->token = token;
		error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
		apr_out += error == 0;
		return error == 0;
	}
	lck_mtx_lock(&apr_lock);
	if (token == 0) {
		token = apr_next_token++;
		if (apr_next_token >= 0x01000000u) {
			apr_next_token = 1;
		}
	}
	header->token = token;
	apr_answer.there = false;
	__atomic_store_n(&apr_waited_for, token, __ATOMIC_RELEASE);
	error = glink_send(&glink.channel[CHANNEL_APR], packet, (uint32_t)sizeof(*header) + length);
	if (error != 0) {
		printf("adsp: apr: > opcode %#x to service %u: NOT SENT (%d)\n", opcode, service, error);
	} else {
		apr_out++;
		for (uint32_t waited = 0; waited < ms && !answered; waited++) {
			if (__atomic_load_n(&apr_answer.there, __ATOMIC_ACQUIRE) && apr_answer.token == token) {
				answered = true;
				if (answer != NULL) {
					answer->opcode = apr_answer.opcode;
					answer->token = apr_answer.token;
					answer->length = apr_answer.length;
					memcpy(answer->words, apr_answer.words, sizeof(answer->words));
				}
				break;
			}
			sleep_ms(1);
		}
	}
	__atomic_store_n(&apr_waited_for, 0, __ATOMIC_RELEASE);
	lck_mtx_unlock(&apr_lock);
	return answered;
}

void
hakios_adsp_apr_events(hakios_apr_events_t handler)
{
	apr_events = handler;
}

void
hakios_adsp_apr_events_second(hakios_apr_events_t handler)
{
	apr_events_second = handler;
}

/* A command to one of the DSP's services, and its answer waited for: true, and the answer in apr_answer, if it came. */
static bool
apr_ask(uint8_t service, uint32_t opcode, const void *payload, uint32_t length, uint32_t ms)
{
	return hakios_adsp_apr(service, 0, 0, opcode, payload, length, ms, NULL);
}

/* ---- the battery manager, on the channel PMIC_RTR_ADSP_APPS ------------------------------------------ */

/*
 * On this SoC the audio DSP also runs the battery's and the charger's management -- the fuel gauge,
 * the charging -- and the operating system only asks it how things are: Android's
 * qti_battery_charger.c, Linux's qcom_battmgr.c over pmic_glink.c, on the channel PMIC_RTR_ADSP_APPS
 * that the DSP opens. A message is a header (owner 32778, the battery manager; type 1, request and
 * answer, or 2, a notice; an opcode) and its words; a property is asked for with opcode 0x30 (the
 * battery's) or 0x32 (the USB port's), the battery's number (0), the property's number and a word
 * that a get does not use, and is answered with the property's number, its value and a result (0:
 * good). Only gets are sent from here: nothing is set, no limit, no current, no notice asked for.
 * With adsp=1 (battmgr=0: not) it is asked every BATTMGR_SECONDS while the DSP runs, and what it says
 * goes to bsd/dev/board/battery.c (hakios_battery_report()), and from there to the power source
 * that Darwin reads (iokit/Kernel/BoardBattery.cpp). battmgr=2: every property once, for the log.
 * Between two rounds the USB port alone is asked about every half second, and a charger plugged in or
 * pulled out has a round made at once and two more after it (board/plug_watch_core.h): Darwin hears of it
 * within a second, not up to a round later (after the idea of the OnePlus Nord 2 port's piece 0703).
 * battmgr_plug=MS: the port looked at every MS milliseconds instead (100 to 5000); battmgr_plug=0: the rounds alone, as before.
 * Units: capacity in hundredths of a percent, voltage in uV, current in uA (more than 0 while the
 * battery takes charge), the temperature in hundredths of a degree, charges in uAh.
 * The properties' numbers are this phone's firmware's, read with battmgr=2 and checked against what
 * Android shows at the same moment (dumpsys battery, /sys/class/power_supply/battery): up to 9 they
 * are those of Linux's qcom_battmgr.c (sm8350), from there on one more property comes before the
 * temperature, so the temperature is 13, not 12, and the charge counter, the cycles, the designed and
 * the learnt full charge are 15 to 18.
 */
#define BATTMGR_OWNER           32778
#define BATTMGR_REQUEST         1
#define BATTMGR_NOTICE          2
#define BATTMGR_BATTERY_GET     0x30
#define BATTMGR_USB_GET         0x32
#define BATT_STATUS             0               /* Linux's POWER_SUPPLY_STATUS_*: 1 charging, 2 discharging, 3 not charging, 4 full */
#define BATT_HEALTH             1
#define BATT_PRESENT            2
#define BATT_CAPACITY           4
#define BATT_VOLT_NOW           7
#define BATT_CURR_NOW           9
#define BATT_TEMP               13              /* hundredths of a degree: 3900 when Android says 39.0 */
#define BATT_CHG_COUNTER        15              /* the charge in the battery now, uAh */
#define BATT_CYCLE_COUNT        16
#define BATT_CHG_FULL_DESIGN    17              /* 5000000 uAh */
#define BATT_CHG_FULL           18              /* the full charge as the fuel gauge has learnt it, uAh */
#define USB_VOLT_NOW            1               /* uV */
#define USB_CURR_NOW            3               /* uA, what the port gives */
#define USB_TYPE                6               /* Linux's POWER_SUPPLY_USB_TYPE_*: 1 here, a computer's port */
#define USB_ONLINE              0
#define BATTMGR_SECONDS         10
#include "plug_watch_core.h"         /* when a plug between two rounds calls for one at once */

struct battmgr_message {
	uint32_t owner, type, opcode;
	uint32_t words[3];                      /* asked: battery, property, value; answered: property, value, result */
};

static struct {
	volatile uint32_t answers, notices;
	uint32_t opcode, property, value, result, length;
	bool wanted;
	volatile bool runs;
} battmgr;

static void
battmgr_input(const uint8_t *data, uint32_t length)
{
	struct battmgr_message m;

	bzero(&m, sizeof(m));
	memcpy(&m, data, length < sizeof(m) ? length : sizeof(m));
	if (m.owner != BATTMGR_OWNER || length < 12) {
		printf("adsp: battmgr: < %u bytes of owner %u, type %u, opcode %#x: not the battery manager's\n", length, m.owner,
		    m.type, m.opcode);
		return;
	}
	if (m.type == BATTMGR_NOTICE) {
		if (battmgr.notices++ < 8) {
			tell("adsp: battmgr: < a notice, opcode %#x, %u bytes (%#x %#x %#x)\n", m.opcode, length, m.words[0], m.words[1],
			    m.words[2]);
		}
		return;
	}
	battmgr.opcode = m.opcode;
	battmgr.property = m.words[0];
	battmgr.value = m.words[1];
	battmgr.result = m.words[2];
	battmgr.length = length;
	os_atomic_inc(&battmgr.answers, release);
}

/* One property asked for and its answer waited for (a second at most); one thread asks at a time (battmgr_thread). */
static bool
battmgr_get(uint32_t opcode, uint32_t property, uint32_t *value)
{
	struct battmgr_message q = { BATTMGR_OWNER, BATTMGR_REQUEST, opcode, { 0, property, 0 } };
	uint32_t before = os_atomic_load(&battmgr.answers, acquire);

	if (glink_send(&glink.channel[CHANNEL_PMIC], &q, sizeof(q)) != 0) {
		return false;
	}
	for (unsigned ms = 0; ms < 1000; ms++) {
		if (os_atomic_load(&battmgr.answers, acquire) != before) {
			if (battmgr.opcode != opcode || battmgr.property != property || battmgr.length < sizeof(struct battmgr_message)) {
				before = battmgr.answers;       /* (somebody else's answer: wait on) */
				continue;
			}
			if (battmgr.result != 0) {
				return false;
			}
			*value = battmgr.value;
			return true;
		}
		sleep_ms(1);
	}
	return false;
}

/* Some gauges report the charge counter in 1/100 uAh, unlike their full and design capacity fields
 * (Linux's qti_battery_charger.c divides the property by 100 for POWER_SUPPLY_PROP_CHARGE_COUNTER):
 * the board's adsp { } charge_counter_divisor says which. */
static uint32_t
battmgr_charge_uah(uint32_t raw)
{
	return (uint32_t)((raw + charge_counter_divisor / 2ull) / charge_counter_divisor);
}

static volatile bool adsp_dark;         /* hakios_adsp_dark(): the screen is dark (backlight.c, dark_wakers=1) */

void hakios_adsp_dark(bool dark);
void
hakios_adsp_dark(bool dark)
{
	static bool parsed;
	static uint32_t dark_pm;

	if (!parsed) {
		PE_parse_boot_argn("dark_pm", &dark_pm, sizeof(dark_pm));
		parsed = true;
	}
	adsp_dark = dark;
	if (fix.see_dark != 0 && see_want_dark != dark) {
		see_want_dark = dark;
		link_kick();            /* (the sensor streams are the link thread's to stop or start: not from the backlight's call) */
	}
	if ((dark_pm & 2) != 0 && dark != dark_pm_dsps_on) {
		dark_pm_dsps_on = dark;
		tell("dark_pm dsps: %s: fastrpc wait %u ms, glink idle cap %u ms, battmgr port look every 8 rounds (was 50/50/4); sensor streams untouched\n",
		    dark ? "dark" : "wake, all back to lit values", dark ? DARK_PM_RPC_MS : 10, dark ? DARK_PM_LINK_MS : 8);
	}
}

static void
battmgr_thread(__unused void *parameter, __unused wait_result_t result)
{
	hakios_thread_prefer_e(HK_E_ADSP, "adsp battmgr");
	struct plug_watch watch;
	uint32_t look_ms = PLUG_LOOK_MS_DEFAULT;

	battmgr.runs = true;
	/* boot-arg battmgr_plug=MS: the port looked at that often between rounds; 0: not at all (this part's head) */
	PE_parse_boot_argn("battmgr_plug", &look_ms, sizeof(look_ms));
	look_ms = plug_watch_look_ms(look_ms);
	plug_watch_reset(&watch);
	for (unsigned ms = 0; ms < 15000 && battmgr.wanted && !glink.channel[CHANNEL_PMIC].open; ms += 10) {
		sleep_ms(10);
	}
	if (!glink.channel[CHANNEL_PMIC].open) {
		tell("adsp: battmgr: the DSP has not opened PMIC_RTR_ADSP_APPS: nothing is asked\n");
		battmgr.runs = false;
		thread_terminate(current_thread());
	}
	{
		/* boot-arg battmgr=2: every property once, for the log (which number is which on this phone's firmware) */
		uint32_t mode = 1;

		PE_parse_boot_argn("battmgr", &mode, sizeof(mode));
		for (uint32_t p = 0; mode == 2 && p < 32; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_BATTERY_GET, p, &v);

			tell("adsp: battmgr: battery property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
		for (uint32_t p = 0; mode == 2 && p < 12; p++) {
			uint32_t v = 0;
			bool ok = battmgr_get(BATTMGR_USB_GET, p, &v);

			tell("adsp: battmgr: USB property %u: %s %u (%d)\n", p, ok ? "" : "NO ANSWER", v, (int)v);
		}
	}
	for (unsigned round = 0; battmgr.wanted && glink.up && glink.channel[CHANNEL_PMIC].open; round++) {
		struct hakios_battery_state b = { .size = sizeof(b) };
		uint32_t capacity = 0, status = 0, present = 0, volt = 0, curr = 0, temp = 0, usb = 0;
		uint32_t usb_type = 0, usb_volt = 0, usb_curr = 0, charge = 0;
		static uint32_t full, design, cycles;
		bool good = battmgr_get(BATTMGR_BATTERY_GET, BATT_CAPACITY, &capacity) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_STATUS, &status) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_PRESENT, &present) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_VOLT_NOW, &volt) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_CURR_NOW, &curr) &&
		    battmgr_get(BATTMGR_BATTERY_GET, BATT_TEMP, &temp) &&
		    battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &usb);

		if (good) {
			/* (what may be missing without harm, and the capacities and the cycles only now and then: they hardly change) */
			(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_COUNTER, &charge);
			charge = battmgr_charge_uah(charge);
			if (usb) {
				(void)battmgr_get(BATTMGR_USB_GET, USB_TYPE, &usb_type);
				(void)battmgr_get(BATTMGR_USB_GET, USB_VOLT_NOW, &usb_volt);
				(void)battmgr_get(BATTMGR_USB_GET, USB_CURR_NOW, &usb_curr);
			}
			if (round % 30 == 0 || full == 0) {
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL, &full);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CHG_FULL_DESIGN, &design);
				(void)battmgr_get(BATTMGR_BATTERY_GET, BATT_CYCLE_COUNT, &cycles);
			}
			b.percent_hundredths = (int32_t)capacity;
			b.voltage_uv = (int32_t)volt;
			b.current_ua = (int32_t)curr;
			b.temperature_hundredths = (int32_t)temp;
			b.present = present != 0;
			b.external = usb != 0;
			b.status = (int32_t)status;
			b.charge_uah = (int32_t)charge;
			b.full_uah = (int32_t)full;
			b.design_uah = (int32_t)design;
			b.cycles = (int32_t)cycles;
			b.usb_type = (int32_t)usb_type;
			b.usb_voltage_uv = (int32_t)usb_volt;
			b.usb_current_ua = (int32_t)usb_curr;
			hakios_battery_report(&b);
		}
		if (round < 3 || round % 6 == 0 || !good) {
			tell("adsp: battmgr: %s capacity %u (hundredths of a percent), status %u, present %u, %d uV, %d uA, temperature %d "
			    "(hundredths of a degree), charge %u uAh, USB online %u (type %u, %u uV, %u uA)\n",
			    good ? "the DSP says:" : "NO ANSWER to all of", capacity, status, present, (int)volt, (int)curr, (int)temp,
			    charge, usb, usb_type, usb_volt, usb_curr);
			if (round % 30 == 0 && good) {
				tell("adsp: battmgr: full charge %u uAh, as designed %u uAh, %u cycles\n", full, design, cycles);
			}
		}
		/*
		 * The wait for the next round, cut short when a look at the port finds it is not as this round read it, and
		 * when a round after such a change is due (board/plug_watch_core.h)
		 */
		plug_watch_round(&watch, good ? usb != 0 : -1);
		for (unsigned ms = 0, next_look = look_ms, step; ms < BATTMGR_SECONDS * 1000 && battmgr.wanted && glink.up; ms += step) {
			/* (dark screen: the port looked at every 2 s in steps of 250 ms, not every 500 ms in steps of 50: adsp_dark) */
			step = adsp_dark ? 250 : 50;
			sleep_ms(step);
			if (look_ms != 0 && ms + step >= next_look) {
				uint32_t online = 0;
				bool answered = battmgr_get(BATTMGR_USB_GET, USB_ONLINE, &online);

				next_look += adsp_dark ? (dark_pm_dsps_on ? 8 : 4) * look_ms : look_ms;

				if (plug_watch_look(&watch, answered ? online != 0 : -1, now_us() / 1000)) {
					if (watch.changes <= 20) {
						tell("adsp: battmgr: %s the USB port between two rounds: asked again at once\n",
						    online ? "something plugged into" : "nothing on");
					}
					break;
				}
			}
			if (plug_watch_due(&watch, now_us() / 1000)) {
				break;
			}
		}
	}
	battmgr.runs = false;
	thread_terminate(current_thread());
}

static void
battmgr_start(void)
{
	thread_t thread;

	uint32_t wanted = 1;            /* (on with adsp=1 unless battmgr=0) */

	PE_parse_boot_argn("battmgr", &wanted, sizeof(wanted));
	if (wanted == 0 || battmgr.runs || no_battmgr) {
		return;
	}
	/*
	 * The DSP and resident loader can both report.  battery.c arbitrates them: the DSP wins while
	 * it is speaking, and the loader's cache is the fallback if the DSP goes quiet.  This matters
	 * when a UEFI has no Qualcomm charger protocols: the loader cache stays unknown, but the DSP
	 * can still provide real fuel-gauge readings.
	 */
	battmgr.wanted = true;
	if (kernel_thread_start(battmgr_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
battmgr_stop(void)
{
	battmgr.wanted = false;
	for (unsigned ms = 0; ms < 2000 && battmgr.runs; ms++) {
		sleep_ms(1);
	}
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

/*
 * The link thread's idle backoff. Nothing interrupts it (the doorbells' interrupt is not taken), so it looked every millisecond for ever.
 * Now each look that finds nothing doubles the wait to a cap -- 8 ms while lit, 50 ms while dark -- and any traffic (or a send or a
 * lookup from another thread, which kicks it awake) puts it back to 1 ms at once.
 *   boot-arg link_idle=0 (default 1)     the old fixed millisecond
 *   boot-arg link_idle_ms=N (default 50) the longest wait while dark; link_idle_lit_ms=N (default 8) while lit
 */
extern volatile uint32_t hakios_screen_dark;    /* backlight.c: hakios_dark_wakers() */
static uint32_t link_idle_on = 1, link_idle_dark_ms = 50, link_idle_lit_ms = 8;
static char link_kick_event;
static volatile bool link_kicked;
static thread_t link_self;

static void
link_kick(void)
{
	if (link_idle_on != 0 && current_thread() != link_self) {
		link_kicked = true;
		thread_wakeup((event_t)&link_kick_event);
	}
}

/*
 *   boot-arg adsp_irq=0 (default 1)      the DSP's GLINK (SPI 170) and SMP2P (SPI 172) interrupts (sdmmagpie.dtsi: qcom,glink/adsp, qcom,smp2p-adsp)
 *                   wake the link thread at once; once one has been seen the idle wait is at least 100 ms (the backstop), before that the
 *                   old caps stay. The log's "adsp: link irq" line, every ~5 s, counts interrupts taken against waits that timed out
 */
#define ADSP_IRQ_GLINK_SPI 170
#define ADSP_IRQ_SMP2P_SPI 172
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
static uint32_t link_irq_on = 1;
static uint32_t link_poll;      /* adsp_poll=1: the old busy way, a look every 1 ms while traffic flows */
#define LINK_BUSY_BACKSTOP_US 10000     /* busy and the interrupt is trusted: block on the doorbell, this long at most */
static bool link_irq_attached;
static volatile uint32_t link_irq_taken, link_irq_glink, link_irq_smp2p;
static uint32_t link_waits_timed_out, link_waits_woken;
/* (review, 2026-12-13) only the GLINK line lengthens the wait: SMP2P alone (it rings at the DSP's start) says nothing of the packets; and
 * traffic found by LINK_IRQ_MISSES_MAX waits in a row that timed out (the interrupt did not say) gives the long wait up: the old caps */
#define LINK_IRQ_MISSES_MAX 5
static uint32_t link_irq_misses;
static bool link_last_timed_out;
#define LINK_SAID_LOOKS_MAX 4   /* looks in a row with no wait after an announcement (link_nap); then the 1 ms wait, as before */
static uint32_t link_said_looks;

static void
link_irq_handler(__unused void *context, uint32_t intid)
{
	os_atomic_inc(&link_irq_taken, relaxed);
	if (intid == ADSP_IRQ_GLINK_SPI + 32) {
		os_atomic_inc(&link_irq_glink, relaxed);
	} else {
		os_atomic_inc(&link_irq_smp2p, relaxed);
	}
	link_kicked = true;     /* (also when the link thread itself is running: it must not sleep long over what just arrived) */
	thread_wakeup((event_t)&link_kick_event);
}

static void
link_irq_start(void)
{
	PE_parse_boot_argn("adsp_irq", &link_irq_on, sizeof(link_irq_on));
	PE_parse_boot_argn("adsp_poll", &link_poll, sizeof(link_poll));
	if (link_irq_on == 0 || link_idle_on == 0 || link_irq_attached) {
		return;
	}
	kern_return_t a = gic_v3_spi_attach(ADSP_IRQ_GLINK_SPI + 32, true, link_irq_handler, NULL);
	kern_return_t b = gic_v3_spi_attach(ADSP_IRQ_SMP2P_SPI + 32, true, link_irq_handler, NULL);
	link_irq_attached = a == KERN_SUCCESS || b == KERN_SUCCESS;
	printf("adsp: link irq: GLINK SPI %u %s, SMP2P SPI %u %s: the link thread waits on them (backstop 100 ms once one has fired; busy: %s)\n",
	    ADSP_IRQ_GLINK_SPI, a == KERN_SUCCESS ? "attached" : "NOT attached", ADSP_IRQ_SMP2P_SPI, b == KERN_SUCCESS ? "attached" : "NOT attached", link_poll ? "polls every 1 ms (adsp_poll=1)" : "blocks on the doorbell, 10 ms backstop");
}

static void
link_irq_stats(void)
{
	static uint64_t next;
	uint64_t now = now_us();

	if (!link_irq_attached || now < next) {
		return;
	}
	next = now + 5000000;
	printf("adsp: link irq: %u interrupts (glink %u, smp2p %u), %u waits woken, %u timed out (backstop)%s\n", link_irq_taken, link_irq_glink,
	    link_irq_smp2p, link_waits_woken, link_waits_timed_out, link_irq_taken == 0 ? ": never fired, the backstop polls" :
	    link_irq_glink == 0 ? ": GLINK never fired, the old caps" : link_irq_misses >= LINK_IRQ_MISSES_MAX ? ": not trusted, the old caps" : "");
}

static void
link_nap(uint32_t *idle_us, bool busy)
{
	uint32_t cap = (hakios_screen_dark != 0 ? (dark_pm_dsps_on ? DARK_PM_LINK_MS : link_idle_dark_ms) : link_idle_lit_ms) * 1000;

	if (link_irq_attached && busy && link_irq_misses < LINK_IRQ_MISSES_MAX) {
		if (!link_last_timed_out) {
			link_irq_misses = 0;
		} else if (link_irq_glink != 0 && ++link_irq_misses == LINK_IRQ_MISSES_MAX) {
			printf("adsp: link irq: traffic found %u times in a row by a wait that timed out: the GLINK interrupt is not trusted, the old caps\n",
			    LINK_IRQ_MISSES_MAX);
		}
	}
	if (link_irq_attached && link_irq_glink != 0 && link_irq_misses < LINK_IRQ_MISSES_MAX && cap < 100000) {
		cap = 100000;
	}
	link_irq_stats();

	if (link_idle_on == 0 || cap <= 1000) {
		sleep_us(1000);
		return;
	}
	/*
	 * (an interrupt or a kick came while the last look ran: what the next look finds was announced). Taken and cleared in one
	 * exchange: a kick between a plain read and the clear was lost and cost the whole wait, 10 ms on the busy path below; one
	 * after the exchange is seen by the check after assert_wait.
	 */
	bool said = __atomic_exchange_n(&link_kicked, false, __ATOMIC_SEQ_CST);

	/*
	 * (Linux's qcom_glink_native_intr() takes the rx queue from the interrupt, with no timer: an announcement that came during a read
	 * is the next interrupt, taken at once. So here, trusted as the busy branch below, the look is made again at once. Bounded by
	 * LINK_SAID_LOOKS_MAX; a wait resets the count. adsp_poll=1 keeps the old way.)
	 */
	if (said && link_irq_attached && link_irq_glink != 0 && link_irq_misses < LINK_IRQ_MISSES_MAX && !link_poll &&
	    link_said_looks < LINK_SAID_LOOKS_MAX) {
		link_said_looks++;
		link_last_timed_out = false;    /* (as a woken wait: nothing timed out) */
		return;
	}
	link_said_looks = 0;
	if (busy || said) {
		*idle_us = 1000;
		if (busy && !said && !link_poll && link_irq_attached && link_irq_glink != 0 && link_irq_misses < LINK_IRQ_MISSES_MAX) {
			*idle_us = LINK_BUSY_BACKSTOP_US;       /* (the look drained the queue: the next batch comes with a doorbell) */
		}
	} else {
		*idle_us = *idle_us * 2 > cap ? cap : *idle_us * 2;
	}
	assert_wait_timeout((event_t)&link_kick_event, THREAD_UNINT, *idle_us, NSEC_PER_USEC);
	if (link_kicked) {
		thread_wakeup((event_t)&link_kick_event);       /* (a kick between the look and the wait: wake ourselves) */
	}
	bool timed_out = thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;

	/* (the kick that woke this wait is taken here: the look after finds what it announced, and a later kick is the next nap's) */
	(void)__atomic_exchange_n(&link_kicked, false, __ATOMIC_SEQ_CST);
	link_last_timed_out = timed_out && !said;
	if (timed_out) {
		link_waits_timed_out++;
	} else {
		link_waits_woken++;
	}
}

static void
link_idle_args(void)
{
	PE_parse_boot_argn("link_idle", &link_idle_on, sizeof(link_idle_on));
	PE_parse_boot_argn("link_idle_ms", &link_idle_dark_ms, sizeof(link_idle_dark_ms));
	PE_parse_boot_argn("link_idle_lit_ms", &link_idle_lit_ms, sizeof(link_idle_lit_ms));
}


static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	hakios_thread_prefer_e(HK_E_ADSP, "adsp link");
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;

	uint32_t idle_us = 1000, heard = glink.heard;
	bool busy = false;

	link_self = current_thread();
	link_idle_args();
	link_irq_start();
	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		busy = busy || glink.heard != heard;
		heard = glink.heard;
		link_nap(&idle_us, busy);
		busy = false;
		adsp_see_dark_poll();
		doorbells();
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			last = words;
			busy = true;
			dsp_listen(&words);
			if ((dsp_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				/*
				 * (whoever sends to it would wait five seconds for an intent it never gives, and a question over APR
				 * for an answer that never comes -- the sound's and the microphones' way down, a command after another,
				 * and the battery's every round: they fail at once from here, as on Linux once the DSP has crashed)
				 */
				lck_mtx_lock(&glink_lock);
				glink.given_up = true;
				lck_mtx_unlock(&glink_lock);
				printf("adsp: link: THE AUDIO DSP SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", dsp_state(&words));
				show_crash_reason();
			}
		}
		for (;;) {
			unsigned from = CHANNELS;

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = NULL;
			for (unsigned c = 0; c < CHANNELS && packet == NULL; c++) {
				struct glink_channel *channel = &glink.channel[c];

				if ((packet = channel->first) != NULL) {
					channel->first = packet->next;
					channel->last = channel->first == NULL ? NULL : channel->last;
					from = c;
				}
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			busy = true;
			if (from == CHANNEL_QRTR) {
				qrtr_input(packet->data, packet->length);
			} else if (from == CHANNEL_PMIC) {
				battmgr_input(packet->data, packet->length);
			} else if (from == CHANNEL_FASTRPC && fix.fastrpc != 0) {
				fastrpc_input(packet->data, packet->length);
			} else if (from == CHANNEL_SSR || from == CHANNEL_FASTRPC) {
				extra_input(from, packet->data, packet->length);
			} else {
				apr_input(packet->data, packet->length);
			}
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
	}
	link_runs = false;
	thread_terminate(current_thread());
}

static void
link_stop(void)
{
	struct glink_packet *packet;

	fastrpc_stop();         /* (before the link: its thread sends, and waits for answers, through it) */
	if (link_runs) {
		link_wanted = false;
		for (unsigned ms = 0; ms < 2000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("adsp: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams, APR %u and %u "
		    "packets; its doorbells heard: GLINK %u, SMP2P %u\n", link_runs ? "THE THREAD DOES NOT END" : "down", glink.said,
		    glink.heard, qrtr_out, qrtr_in, apr_out, apr_in, doorbell.glink, doorbell.smp2p);
	}
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	qrtr_peer = 0;
	adsp_see_end(false);            /* (the link is down: nothing can be told; its summary, if the run's end has not written it) */
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the audio DSP has put into its own");
	if (!glink_find()) {
		printf("adsp: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("adsp: %u: our queue: %u bytes at %#lx, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#lx, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, SMEM_PHYS + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, SMEM_PHYS + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("adsp: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, printable(name, sizeof(name), name, sizeof(name)));
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	if (link_runs) {
		/* (link_stop() went on after two seconds without it: a second thread would read the same queue as the first) */
		printf("adsp: %u: the link's thread from before has not ended: GLINK is not taken up again\n", step);
		return false;
	}
	announce("take up GLINK with the audio DSP: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	lck_mtx_lock(&glink_lock);
	glink.features = GLINK_INTENT_REUSE;
	glink.agreed = glink.broken = glink.given_up = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = channel->openings = 0;
		channel->off = (c == CHANNEL_SSR || c == CHANNEL_FASTRPC) && !fix.chan;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	apr_in = apr_out = 0;
	audio_up = false;
	bzero(glink.others, sizeof(glink.others));
	glink.trace = 60;
	glink.up = true;
	qrtr_hellos = qrtr_in = qrtr_out = qrtr_lookups = qrtr_hello_answered = qrtr_ours_seen = 0;
	adsp_see_prepare();             /* (adsp_see=N: a client, waiting for the service's NEW_SERVER) */
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("adsp: %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	fastrpc_start();                /* (adsp_fastrpc=N: its thread waits for the DSP to open the channel itself) */
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);
	printf("adsp: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s, \"apr_audio_svc\" %s; "
	    "the DSP also opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" :
	    "NOT AGREED", glink.features, glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN",
	    glink.channel[CHANNEL_APR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_QRTR].open;
}

/* ---- step 10: QRTR ---------------------------------------------------------------------------------- */

static bool
step_qrtr(void)
{
	unsigned services = 0;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	/* boot-arg adsp_listen=N: for how many seconds (default 3) the services the DSP tells of are written down */
	PE_parse_boot_argn("adsp_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR on the channel: the DSP's hello (answered from the link's thread), and the services it tells of");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	printf("adsp: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr_hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr_peer,
	    services, qrtr_lookups, qrtr_in, qrtr_out);
	return qrtr_hellos != 0;
}

/* ---- step 11: APR ---------------------------------------------------------------------------------- */

static bool
step_apr(void)
{
	uint32_t wait_seconds = 10, asked = 0, state = 0;
	uint64_t began = now_us();

	/* boot-arg adsp_apr_wait=N: for how many seconds (default 10) the core service is asked whether the audio services are up */
	PE_parse_boot_argn("adsp_apr_wait", &wait_seconds, sizeof(wait_seconds));
	announce("ask the audio DSP's core service over APR whether the audio services are up (again and again, as Android "
	    "does), then which services it has");
	for (unsigned ms = 0; ms < 3000 && !glink.channel[CHANNEL_APR].open; ms++) {
		sleep_ms(1);
	}
	if (!glink.channel[CHANNEL_APR].open) {
		printf("adsp: %u: the channel \"apr_audio_svc\" is not open: the DSP has not opened it\n", step);
		return false;
	}
	while (now_us() - began < wait_seconds * 1000000ull) {
		asked++;
		if (apr_ask(APR_SVC_ADSP_CORE, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 500) &&
		    apr_answer.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE) {
			state = apr_answer.words[0];
			if (state == 1) {
				break;
			}
		}
		sleep_ms(200);
	}
	audio_up = state == 1;
	printf("adsp: %u: %s after %llu ms and %u questions (the last answer: opcode %#x, %u bytes, %#x)\n", step, state == 1 ?
	    "THE AUDIO SERVICES ARE UP" : "THE AUDIO SERVICES DO NOT SAY THEY ARE UP", (now_us() - began) / 1000, asked,
	    apr_answer.opcode, apr_answer.length, apr_answer.words[0]);
	if (apr_ask(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0, 1000)) {
		char line[400];
		int at = 0;

		for (uint32_t i = 0; i < apr_answer.length / 4 && i < 64 && at < (int)sizeof(line) - 12; i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %#x", apr_answer.words[i]);
		}
		printf("adsp: %u: the services and their versions (opcode %#x, %u bytes):%s\n", step, apr_answer.opcode,
		    apr_answer.length, line);
	} else {
		printf("adsp: %u: no answer to the question of the services' versions\n", step);
	}
	return state == 1;
}

/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
	step_qrtr, step_apr,
};

static bool keep;                       /* the DSP and the link stay up while the system runs (adsp_keep, adsp=1) */

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	if (dsp_started && done == last_step && keep) {
		printf("adsp: THE AUDIO DSP STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* When the run ends in order: a DSP that runs is shut down, for the next kernel to start again. */
void
hakios_adsp_stop(void)
{
	/*
	 * (adsp_restart: a restart under way is waited for -- it looks at supervise_wanted between its steps and ends after the one
	 * it is in --, so that it neither starts the DSP again nor the sound after this has taken them down)
	 */
	lck_mtx_lock(&restart_lock);
	adsp_stopped = true;
	supervise_wanted = false;
	lck_mtx_unlock(&restart_lock);
	battmgr_stop();
	hakios_sound_dsp_down();               /* the amplifiers, the stream and the port first, while the DSP still listens */
	hakios_mic_dsp_down();                 /* ... and the microphones' path: its stream, its votes and clocks, the codec */
	adsp_see_end(true);                    /* (adsp_see=N: the sensors' streams, while the DSP still listens) */
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		unsigned services = 0;
		uint32_t node = qrtr_peer;
		bool down;

		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			services += qrtr_servers[i].there;
		}
		down = dsp_shutdown("the run is about to end");
		/* (said again at the end: a long run's log keeps its beginning and its end, and the middle may be gone) */
		tell("adsp: the audio DSP is off: it had been up%s (node %u, %u services; audio services %s), it %s, and TrustZone %s\n",
		    node ? " and linked" : ", NOT LINKED", node, services, audio_up ? "up" : "NOT UP", stopped_by_its_word ?
		    "stopped when asked" : "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
hakios_adsp_quiesce(void)
{
	hakios_sound_quiesce();                /* the amplifiers off, whatever the DSP's state */
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t done = 0;

	for (step = 1; step <= last_step; step++) {
		if (!steps[step - 1]()) {
			printf("adsp: step %u: FAILED; the steps after it are not attempted\n", step);
			break;
		}
		printf("adsp: step %u: done\n", step);
		done = step;
	}
	step = done;
	new_from = STEPS + 1;
	steps_over(done);
	printf("adsp: over after step %u; %s\n", done, last_write);
}

/*
 * The fallback (boot-arg adsp_restart, the comment of fixes_read()): when the DSP gives up -- the link's thread has seen
 * its "slave-kernel" word say so and set glink.given_up -- the sound, the microphones and the battery are taken down, the DSP
 * is shut down (as on the way out), its old words are cleared, and steps 2 to 11 are run again (the image is read again --
 * step 5 gives its memory back once it is in the DSP's --, goes back in, and the DSP is started afresh), then the sound and
 * the microphones are started again. With the
 * sensors' domain's 40 s start-up timer that is about 35 s of sound and a few seconds without it, over and over. Linux does
 * the same when a DSP crashes (qcom_q6v5_pas: the subsystem restart). Up to N times, and no more if a start fails.
 */
static uint32_t restarted;

static void
dsp_item_clear(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_THEIRS, &size);

	/* (the DSP is off: its words are nobody's to change but a start's; a stale "up" or "given up" must not be read as new) */
	for (uint32_t entry = 0; at != 0 && size >= sizeof(struct smp2p) && entry < 16; entry++) {
		smem_poke(at + SMP2P_AT_VALUE(entry), 0);
	}
}

static void
supervisor_thread(__unused void *parameter, __unused wait_result_t result)
{
	while (supervise_wanted && restarted < fix.restart) {
		bool gave_up;

		sleep_ms(250);
		lck_mtx_lock(&glink_lock);
		gave_up = glink.up && glink.given_up;
		lck_mtx_unlock(&glink_lock);
		if (!gave_up || !dsp_started || leaving) {
			continue;
		}
		/* (held to the end of the restart: hakios_adsp_stop() waits for it, and none begins once that has run) */
		lck_mtx_lock(&restart_lock);
		if (!supervise_wanted || adsp_stopped) {
			lck_mtx_unlock(&restart_lock);
			break;
		}
		restarted++;
		tell("adsp: THE AUDIO DSP HAS GIVEN UP: it is started again (adsp_restart, %u of %u): the sound, the microphones and the "
		    "battery are taken down first\n", restarted, fix.restart);
		battmgr_stop();
		hakios_sound_dsp_down();
		hakios_mic_dsp_down();
		lck_mtx_lock(&dsp_lock);
		if (!dsp_shutdown("it has given up")) {
			lck_mtx_unlock(&dsp_lock);
			tell("adsp: the audio DSP could not be shut down: it is not started again\n");
			lck_mtx_unlock(&restart_lock);
			break;
		}
		lck_mtx_unlock(&dsp_lock);
		dsp_item_clear();
		sleep_ms(500);
		restarting = true;
		new_from = STEPS + 1;
		/* (from step 2: step 5 gave back the image's memory once it was in the DSP's, so it is read again; 3 is a no-op when open) */
		for (step = 2; step <= STEPS && supervise_wanted; step++) {
			if (!steps[step - 1]()) {
				break;
			}
		}
		restarting = false;
		if (step <= STEPS) {
			tell("adsp: THE AUDIO DSP DID NOT COME UP AGAIN: step %u %s (%s)\n", step, supervise_wanted ? "failed" :
			    "was not reached, the run ends", last_write);
			lck_mtx_lock(&dsp_lock);
			if (dsp_started) {
				dsp_shutdown("it did not come up again");
			}
			lck_mtx_unlock(&dsp_lock);
			lck_mtx_unlock(&restart_lock);
			break;
		}
		step = STEPS;
		tell("adsp: THE AUDIO DSP IS UP AGAIN (restart %u): node %u\n", restarted, qrtr_peer);
		if (supervise_wanted) {         /* (the run's end, waiting for this, takes the DSP down next: nothing started for it) */
			hakios_sound_dsp_up();
			hakios_mic_dsp_up();
			battmgr_start();
		}
		lck_mtx_unlock(&restart_lock);
	}
	supervise_wanted = false;
	thread_terminate(current_thread());
}

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();
	unsigned services = 0;

	/* (the firmware may be on the root file system, which is not mounted yet when this begins: a minute at most) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	run_steps();
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	if (step == STEPS && dsp_started) {
		tell("adsp: THE AUDIO DSP IS UP AND LINKED, its audio services up (APR), %llu ms after the kernel began on it (the "
		    "root's waited for included): node %u, %u services; it stays on\n", (now_us() - began) / 1000, qrtr_peer, services);
		hakios_sound_dsp_up();         /* (boot-arg sound=N: the speakers' path, board/sound.c) */
		hakios_mic_dsp_up();           /* (boot-arg mic=N: the microphones' path, board/mic.c) */
		battmgr_start();                /* (how the battery is, from the DSP; battmgr=0: not asked) */
		lck_mtx_lock(&restart_lock);
		if (fix.restart != 0 && !adsp_stopped) {
			thread_t supervisor;

			supervise_wanted = true;
			if (kernel_thread_start(supervisor_thread, NULL, &supervisor) == KERN_SUCCESS) {
				thread_deallocate(supervisor);
			} else {
				supervise_wanted = false;
			}
		}
		lck_mtx_unlock(&restart_lock);
	} else {
		tell("adsp: THE AUDIO DSP DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	thread_terminate(current_thread());
}

/*
 * An SM7150 (Snapdragon 730: the Mi 9T, "davinci"; board feature "adsp-sm7150"): the numbers of its audio DSP, from the phone's
 * own device tree (davinci-data/phone.dts) where this file's other phones have them in board.dts. The DSP is the same
 * Hexagon of LPASS under the same TrustZone image (qcom,pas-id of qcom,lpass@62400000: 1), its shared-memory items are the
 * same (smp2p-adsp's <443 429>, smem-id 423, GLINK's 478 to 480 in the partition with processor 2), its channels the same
 * ("IPCRTR", "apr_audio_svc") and APR the same (domains 4 and 5, services 3 AVCS, 4 AFE, 7 ASM, 8 ADM). What differs:
 *   - no IPCC: the doorbells go through APCS (above), and nothing is read back
 *   - memory pil_adsp_region@95700000, 0x2600000 bytes (the image loads from 0x95700000 to 0x97d00000)
 *   - shared memory smem_region at 0x86000000, 0x200000 bytes, its hardware lock TCSR mutex 3 (0x1f43000)
 *   - the command database is where the stock boot loader leaves it (0x85f20000: board.dts rpmh { } says so too and is
 *     used if it is there) and the sequencer is apps_rsc 0x18220000, TCSs from +0xd00
 *   - the always-on processor's mailbox is the same QMP at 0xc300000 (rung by APCS bit 0)
 *   - the firmware is adsp.mdt and adsp.b00 to b26 (18 MB: the phone's modem partition, /vendor/firmware_mnt/image)
 *   - no battery manager: that is the SM7325 DSP's job, over a channel this one does not open
 * The ADSP's rails are lcx.lvl and lmx.lvl at level 384 (dt: vdd_lpi_cx and vdd_lpi_mx, qcom,vdd_cx-uV-uA 385), as before.
 */
static void
chip_sm7150(const struct hakios_board *board)
{
	sm7150 = true;
	smem_phys_v = 0x86000000u;
	smem_size_v = 0x200000u;
	cmd_db_phys_v = board->rpmh.cmd_db != 0 ? board->rpmh.cmd_db : 0x85f20000u;
	cmd_db_size_v = board->rpmh.cmd_db != 0 ? board->rpmh.cmd_db_size : 0x20000u;
	rsc.phys = board->rpmh.rsc != 0 ? board->rpmh.rsc : 0x18220000u;
	tcs_offset_v = board->rpmh.rsc != 0 ? board->rpmh.tcs_offset : 0xd00u;
	aoss.phys = 0x0c300000u;
	smem_lock.phys = 0x01f43000u;
	adsp_firmware = "fw";
	adsp_memory = 0x95700000u;
	adsp_memory_size = 0x2600000u;
	no_battmgr = true;
	printf("adsp: an SM7150: no IPCC (APCS doorbells), shared memory %#x, command DB %#x, the DSP's memory %#x (%#x bytes)\n",
	    smem_phys_v, cmd_db_phys_v, adsp_memory, adsp_memory_size);
}

/* Called while the system starts (bsd/dev/board/drivers.c), after the Wi-Fi's start has been set going. */
void
hakios_adsp_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("adsp_step", &last_step, sizeof(last_step));
	fixes_read();
	/* (the davinci: on unless adsp=0, sm7150_default()) */
	on = sm7150_default() ? 1 : 0;
	PE_parse_boot_argn("adsp", &on, sizeof(on));
	if (last_step == 0 && on != 1) {
		return;
	}
	if (hakios_board_has(HAKIOS_HAS_ADSP_SM7150) && !hakios_board_has(HAKIOS_HAS_ADSP)) {
		chip_sm7150(board);
	} else {
		if (!hakios_board_has(HAKIOS_HAS_ADSP) || board->adsp.firmware == NULL || board->adsp.memory == 0 ||
		    board->adsp.memory_size == 0) {
			printf("adsp: adsp=1 and adsp_step=N are for a phone's audio DSP: this board's board.dts lists no \"adsp\" with "
			    "an adsp { } section\n");
			return;
		}
		if (board->rpmh.cmd_db == 0 || board->rpmh.rsc == 0 || board->ipc.aoss == 0 || board->ipc.ipcc == 0 ||
		    board->ipc.smem == 0 || board->ipc.smem_lock == 0) {
			printf("adsp: disabled: the SoC file does not say where RPMh and the way to the other processors are (rpmh { }, "
			    "ipc { }): the DSP's supplies are asked for there, and the DSP is talked to through it\n");
			return;
		}
		cmd_db_phys_v = board->rpmh.cmd_db;
		cmd_db_size_v = board->rpmh.cmd_db_size;
		tcs_offset_v = board->rpmh.tcs_offset;
		smem_phys_v = board->ipc.smem;
		smem_size_v = board->ipc.smem_size;
		rsc.phys = board->rpmh.rsc;
		aoss.phys = board->ipc.aoss;
		ipcc.phys = board->ipc.ipcc;
		smem_lock.phys = board->ipc.smem_lock;
		adsp_firmware = board->adsp.firmware;
		adsp_memory = board->adsp.memory;
		adsp_memory_size = board->adsp.memory_size;
	}
	if (board->adsp.charge_counter_divisor != 0) {
		charge_counter_divisor = board->adsp.charge_counter_divisor;
	}
	if (last_step == 0) {
		/* all of it, on a thread of its own, and left up */
		last_step = STEPS;
		keep = true;
		quiet = false;          /* every step line to the run log too: the phone test needed them */
		pause_ms = 0;
		listen_seconds = 1;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("adsp: no thread: the audio DSP is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("adsp: the audio DSP is being brought up beside the system's start (adsp=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("adsp_keep");
	new_from = last_step;
	PE_parse_boot_argn("adsp_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("adsp_pause", &pause_ms, sizeof(pause_ms));
	printf("adsp: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	run_steps();
	if (option("adsp_return")) {
		printf("adsp: back to the loader (adsp_return)\n");
		loader_return();
	}
	printf("adsp: the system goes on starting\n");
}
