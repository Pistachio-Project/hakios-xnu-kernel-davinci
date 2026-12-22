/*
 * The NFC controller: an NXP part behind Qualcomm's "qcom,nq-nci" node, speaking NCI over I2C. A diagnostic only:
 * nothing of it is given to Darwin.
 *
 *   1   powered up, CORE_RESET (keeping its configuration) and CORE_INIT, the chip and firmware version said,
 *           powered down
 *   2   the same, then ISO 14443-A/B and 15693 polling for 60 s: the kind and the UID's length of each tag held
 *           to the phone (never the UID), then powered down
 *
 * What it never does: raise the firmware download pin, send CORE_SET_CONFIG or a proprietary (GID 0xF) command,
 * touch NFCEE (the secure element), or make the chip listen (card emulation).
 *
 * Where each number is from ("vendor" is Xiaomi_Kernel_OpenSource davinci-p-oss drivers/nfc/nq-nci.c, "Linux" is
 * torvalds/linux 72b3a0e):
 *   pins and address   the board's nfc { } (Android's device tree, i2c@888000/nq@28)
 *   power              vendor nfc_ioctl_power_states() and nfcc_hw_check(): download pin low, 10 ms, VEN low, 10 ms,
 *                      VEN high, 10 ms; off is VEN low
 *   IRQ                active high, rising edge (vendor probe: IRQF_TRIGGER_RISING); the edge's bits are Linux
 *                      drivers/pinctrl/qcom/pinctrl-msm.c msm_gpio_irq_set_type()
 *   framing            a 3 byte header, then the payload, read as two transfers (Linux drivers/nfc/nxp-nci/i2c.c)
 *   standby            a write that is not acknowledged is made again, 6 times, 1 ms apart (vendor nqx_standby_write())
 *   NCI                Linux include/net/nfc/nci.h, net/nfc/nci/{core,ntf}.c
 *   version            the last 4 bytes of CORE_INIT_RSP (NCI 1) or of CORE_RESET_NTF (NCI 2): chip type, ROM,
 *                      firmware major, minor (Xiaomi phoenix-r-oss nq-nci.h:63-66, get_nfcc_hw_info())
 * UNCONFIRMED: which chip it is and where its reference clock comes from (the node names no clock; CLKREQ, an input,
 * is left alone). NOT RUN ON A PHONE: tested against a model of the chip only (workbench/nfc_driver_test.c).
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

static vm_offset_t tlmm;
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"
#include "i2c_gpio.h"          /* the bus by hand, 100 kHz (Android runs its engine at 1 MHz; the traffic here is tiny) */
#include "tlmm_irq.h"

#define WIRED                   (&hakios_board()->nfc)
#define INTR_TARGET_APPS        (3u << 5)       /* kpss_val 3, vendor pinctrl-sdmmagpie.c (as gt9889.c) */
#define INTR_TARGET_MASK        (7u << 5)
#define INTR_DETECTION_EDGE_RISING (1u << 2)

#define RESPONSE_MS             500             /* a bound, not a data sheet figure: the vendor waits 60 ms and reads */
#ifndef DISCOVERY_MS                            /* (the host test's is shorter) */
#define DISCOVERY_MS            60000
#endif
#define AGAIN_MS                500             /* between a tag and the next polling, so one tag is not said without end */
#define FRAME_MOST              (3 + 255)

static uint32_t level;
static struct i2c_gpio bus;
static uint32_t found_irq_cfg, found_irq_intr_cfg;
static bool powered, irq_armed, on_bus, leaving;
static uint32_t irq_event, irq_count;

void hakios_nfc_init(void);
void hakios_nfc_quiesce(void);

static bool
nfc_irq(void)
{
	if (!__atomic_load_n(&irq_armed, __ATOMIC_SEQ_CST) || !gpio_edge_latched(WIRED->irq)) {
		return false;
	}
	gpio_edge_clear(WIRED->irq);            /* (an edge: cleared here, so the summary needs no mask) */
	(void)rd(GPIO_INTR_STATUS(WIRED->irq));  /* (the posted clear landed before the level summary is ended) */
	__atomic_fetch_add(&irq_count, 1, __ATOMIC_SEQ_CST);
	thread_wakeup((event_t)&irq_event);
	return true;
}

/* Wait until the chip raises IRQ (it holds it high while it has a frame to give), `ms' at most. */
static bool
wait_irq(uint64_t ms)
{
	uint64_t deadline = now_us() + ms * 1000;

	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		uint64_t now = now_us();
		uint64_t left = now < deadline ? deadline - now : 0;

		if (left == 0) {
			return gpio_get(WIRED->irq);
		}
		assert_wait_timeout((event_t)&irq_event, THREAD_UNINT, (uint32_t)left, NSEC_PER_USEC);
		if (gpio_get(WIRED->irq)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return true;
		}
		gic_v3_spi_unmask(TLMM_SUMMARY_INTID);
		thread_block(THREAD_CONTINUE_NULL);
	}
	return false;
}

/* one transfer on the bus, a write or a read; false if the address or a byte written was not acknowledged */
static bool
transfer(uint8_t *data, unsigned length, bool read)
{
	bool ok;

	__atomic_store_n(&on_bus, true, __ATOMIC_SEQ_CST);
	if (!i2c_gpio_take(&bus)) {
		__atomic_store_n(&on_bus, false, __ATOMIC_SEQ_CST);
		return false;
	}
	i2c_gpio_start(&bus);
	ok = i2c_gpio_write(&bus, (uint8_t)(WIRED->address << 1 | (read ? 1 : 0)));
	for (unsigned i = 0; ok && i < length; i++) {
		if (read) {
			data[i] = i2c_gpio_read(&bus, i + 1 < length);
		} else {
			ok = i2c_gpio_write(&bus, data[i]);
		}
	}
	i2c_gpio_stop(&bus);
	i2c_gpio_give_back(&bus);
	__atomic_store_n(&on_bus, false, __ATOMIC_SEQ_CST);
	return ok;
}

/* The next frame into `frame' (FRAME_MOST bytes): its length, 0 if none came in `ms', -1 if the bus failed. */
static int
receive(uint8_t *frame, uint64_t ms)
{
	if (!wait_irq(ms)) {
		return 0;
	}
	if (!transfer(frame, 3, true) || (frame[2] != 0 && !transfer(frame + 3, frame[2], true))) {
		return -1;
	}
	return 3 + frame[2];
}

/* A command sent and its response received (notifications before it are passed over): the response's length, or 0. */
static int
command(const uint8_t *out, unsigned length, uint8_t *in, const char *name)
{
	bool sent = false;

	for (unsigned i = 0; i < 6 && !sent; i++) {
		if (i != 0) {
			sleep_ms(1);
		}
		sent = transfer((uint8_t *)(uintptr_t)out, length, false);
	}
	if (!sent) {
		hakios_say("nfc: %s: the chip does not acknowledge at 0x%02x\n", name, WIRED->address);
		return 0;
	}
	for (unsigned skipped = 0; skipped < 8; skipped++) {
		int n = receive(in, RESPONSE_MS);

		if (n <= 0) {
			hakios_say("nfc: %s: %s\n", name, n == 0 ? "no response" : "the response could not be read");
			return 0;
		}
		if (in[0] == (0x40 | (out[0] & 0x0f)) && in[1] == out[1] && n >= 4) {
			if (in[3] != 0) {
				hakios_say("nfc: %s: refused, status 0x%02x\n", name, in[3]);
				return 0;
			}
			return n;
		}
	}
	hakios_say("nfc: %s: only other frames, no response\n", name);
	return 0;
}

/*
 * A tag's kind and the length of its UID from RF_INTF_ACTIVATED_NTF (61 05) or RF_DISCOVER_NTF (61 03), 0 if the
 * frame is neither or is cut short. The layouts are Linux's net/nfc/nci/ntf.c. The UID's bytes are not looked at.
 */
static unsigned
tag_of(const uint8_t *frame, unsigned length, const char **kind)
{
	const uint8_t *payload = frame + 3, *params;
	unsigned size = length >= 3 ? length - 3 : 0, mode, count, uid = 0;

	if (length >= 3 && frame[0] == 0x61 && frame[1] == 0x05 && size >= 7) {
		mode = payload[3];
		count = payload[6];
		params = payload + 7;
	} else if (length >= 3 && frame[0] == 0x61 && frame[1] == 0x03 && size >= 4) {
		mode = payload[2];
		count = payload[3];
		params = payload + 4;
	} else {
		return 0;
	}
	if (count > size - (unsigned)(params - payload)) {
		return 0;
	}
	if (mode == 0x00 && count >= 3 && params[2] <= 10 && 3u + params[2] <= count) {         /* A: SENS_RES, NFCID1's length */
		*kind = "ISO14443-A";
		uid = params[2];
	} else if (mode == 0x01 && count >= 5 && params[0] >= 4) {      /* B: SENSB_RES's length; its first 4 bytes are NFCID0 */
		*kind = "ISO14443-B";
		uid = 4;
	} else if (mode == 0x06 && count >= 10) {                       /* V: flags, DSFID, the 8 byte UID */
		*kind = "ISO15693";
		uid = 8;
	}
	return uid;
}

static void
discover(uint8_t *frame)
{
	/* RF_DISCOVER_CMD: A, B and V passive polling, each every period. No listen mode. */
	static const uint8_t poll[] = { 0x21, 0x03, 0x07, 0x03, 0x00, 0x01, 0x01, 0x01, 0x06, 0x01 };
	static const uint8_t idle[] = { 0x21, 0x06, 0x01, 0x00 };
	uint64_t end = now_us() + DISCOVERY_MS * 1000ull;
	unsigned tags = 0;

	if (command(poll, sizeof(poll), frame, "RF_DISCOVER") == 0) {
		return;
	}
	hakios_say("nfc: polling for %u s: hold a tag to the back of the phone\n", DISCOVERY_MS / 1000);
	for (uint64_t now; (now = now_us()) < end && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);) {
		uint64_t ms = (end - now) / 1000 + 1;
		int n = receive(frame, ms < 1000 ? ms : 1000);  /* (a summary left masked by another pin is unmasked again) */
		bool active;
		const char *kind = "";
		unsigned uid;

		if (n < 0) {
			hakios_say("nfc: a notification could not be read\n");
			break;
		}
		if (n == 0 || frame[0] != 0x61 || (frame[1] != 0x05 && frame[1] != 0x03)) {
			continue;
		}
		uid = tag_of(frame, (unsigned)n, &kind);
		tags++;
		if (uid != 0) {
			hakios_say("nfc: tag: %s, UID of %u bytes\n", kind, uid);
		} else {
			hakios_say("nfc: tag: a kind not parsed (notification 61 %02x, %d bytes)\n", frame[1], n);
		}
		if (frame[1] == 0x03 && frame[n - 1] == 2) {
			continue;               /* (several tags: "more notifications follow") */
		}
		active = frame[1] == 0x05;
		if (command(idle, sizeof(idle), frame, "RF_DEACTIVATE") == 0) {
			break;
		}
		/* an activated tag's deactivation ends only at RF_DEACTIVATE_NTF (Linux net/nfc/nci/rsp.c:262-276) */
		for (unsigned i = 0; active && i < 8; i++) {
			active = receive(frame, RESPONSE_MS) > 0 && (frame[0] != 0x61 || frame[1] != 0x06);
		}
		sleep_ms(AGAIN_MS);
		if (command(poll, sizeof(poll), frame, "RF_DISCOVER") == 0) {
			break;
		}
	}
	(void)command(idle, sizeof(idle), frame, "RF_DEACTIVATE");
	hakios_say("nfc: polling ended, %u tags seen\n", tags);
}

/* CORE_RESET keeping the configuration, CORE_INIT, the versions said; true if the chip is initialised */
static bool
initialise(uint8_t *frame)
{
	static const uint8_t reset[] = { 0x20, 0x00, 0x01, 0x00 };
	static const uint8_t init_1[] = { 0x20, 0x01, 0x00 }, init_2[] = { 0x20, 0x01, 0x02, 0x00, 0x00 };
	uint8_t version[4] = { 0 };
	bool nci_2;
	int n;

	if ((n = command(reset, sizeof(reset), frame, "CORE_RESET")) == 0) {
		return false;
	}
	nci_2 = frame[2] == 1;          /* (NCI 1: status, version, configuration status; NCI 2: status, then a notification) */
	hakios_say("nfc: CORE_RESET_RSP status 0x%02x, NCI %s\n", frame[3], nci_2 ? "2.x" : "1.x");
	if (nci_2) {
		n = receive(frame, RESPONSE_MS);
		if (n < 3 + 5 || frame[0] != 0x60 || frame[1] != 0x00) {
			hakios_say("nfc: no CORE_RESET_NTF\n");
			return false;
		}
		hakios_say("nfc: CORE_RESET_NTF trigger 0x%02x, configuration status 0x%02x, NCI version 0x%02x, manufacturer 0x%02x\n",
		    frame[3], frame[4], frame[5], frame[6]);
		if (frame[7] >= 4 && n >= 3 + 9) {
			memcpy(version, frame + n - 4, 4);
		}
	}
	n = nci_2 ? command(init_2, sizeof(init_2), frame, "CORE_INIT") : command(init_1, sizeof(init_1), frame, "CORE_INIT");
	if (n == 0) {
		return false;
	}
	if (!nci_2 && n >= 3 + 5) {
		memcpy(version, frame + n - 4, 4);
	}
	hakios_say("nfc: chip type 0x%02x, ROM 0x%02x, firmware %02x.%02x\n", version[0], version[1], version[2], version[3]);
	return true;
}

/* VEN low, the interrupt off, the IRQ pin as found. VEN and the download pin stay driven low: Android's "off". */
static void
power_off(void)
{
	if (irq_armed) {
		__atomic_store_n(&irq_armed, false, __ATOMIC_SEQ_CST);
		wr(GPIO_INTR_CFG(WIRED->irq), found_irq_intr_cfg);
		wr(GPIO_INTR_STATUS(WIRED->irq), 0);
		wr(GPIO_CFG(WIRED->irq), found_irq_cfg);
	}
	if (powered) {
		gpio_set(WIRED->enable, false);
		powered = false;
		hakios_say("nfc: chip off\n");
	}
}

static void
nfc_thread(__unused void *parameter, __unused wait_result_t result)
{
	static uint8_t frame[FRAME_MOST];
	const unsigned pins[] = { WIRED->enable, WIRED->firmware, WIRED->irq };
	uint32_t cfg;

	for (unsigned i = 0; i < 3; i++) {
		if (((rd(GPIO_CFG(pins[i])) >> 2) & 0xf) != 0) {
			hakios_say("nfc: gpio%u is in use as function %u: nothing touched\n", pins[i], (rd(GPIO_CFG(pins[i])) >> 2) & 0xf);
			goto out;
		}
	}
	hakios_say("nfc: found VEN %u, download pin %u, IRQ %u\n", gpio_get(WIRED->enable), gpio_get(WIRED->firmware), gpio_get(WIRED->irq));
	bus.sda = WIRED->sda;
	bus.scl = WIRED->scl;

	powered = true;
	gpio_output(WIRED->firmware, false, PULL_NONE, 2);      /* (never high: download mode) */
	sleep_ms(10);
	gpio_output(WIRED->enable, false, PULL_NONE, 2);
	sleep_ms(10);

	/* the IRQ pin an input pulled up (the node's nfc_int_active), its rising edge routed to the summary */
	found_irq_cfg = rd(GPIO_CFG(WIRED->irq));
	found_irq_intr_cfg = rd(GPIO_INTR_CFG(WIRED->irq));
	gpio_configure(WIRED->irq, 0, PULL_UP, 2, false);
	cfg = found_irq_intr_cfg & ~(INTR_ENABLE | INTR_DETECTION_MASK | INTR_DIR_CONN_EN | INTR_TARGET_MASK);
	cfg |= INTR_RAW_STATUS_EN | INTR_DETECTION_EDGE_RISING | INTR_POLARITY | INTR_TARGET_APPS;
	wr(GPIO_INTR_CFG(WIRED->irq), cfg);
	wr(GPIO_INTR_STATUS(WIRED->irq), 0);
	__atomic_store_n(&irq_armed, true, __ATOMIC_SEQ_CST);
	if (hakios_tlmm_irq_add(nfc_irq) != KERN_SUCCESS) {
		hakios_say("nfc: the pin controller's interrupt (SPI %u) could not be taken: not powered up\n", TLMM_SUMMARY_SPI);
		power_off();
		goto out;
	}
	wr(GPIO_INTR_CFG(WIRED->irq), cfg | INTR_ENABLE);

	gpio_set(WIRED->enable, true);
	sleep_ms(10);
	if (initialise(frame) && level >= 2) {
		discover(frame);
	}
	hakios_say("nfc: %u interrupts\n", __atomic_load_n(&irq_count, __ATOMIC_SEQ_CST));
	power_off();
out:
	hakios_say("nfc: done\n");
	thread_terminate(current_thread());
}

void
hakios_nfc_init(void)
{
	thread_t thread;

	/* boot-arg nfc=N: 1 = the NFC chip's versions said and the chip off again; 2 = then 60 s of tag polling; 0, the default: off */
	if (!PE_parse_boot_argn("nfc", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_NFC_NQ)) {
		hakios_say("nfc: disabled: this board's board.dts lists no \"nfc-nq\"\n");
		return;
	}
	tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
	if (tlmm != 0 && kernel_thread_start(nfc_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the chip off, the bus's pins back if a transfer was cut off. */
void
hakios_nfc_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&on_bus, __ATOMIC_SEQ_CST)) {
		i2c_gpio_give_back(&bus);
	}
	if (tlmm != 0) {
		power_off();
	}
}
