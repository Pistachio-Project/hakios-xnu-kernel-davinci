/*
 * The NFC controller's driver itself (drivers/board/nfc.c), run as a host program against the model of the SoC's
 * pins with an NCI chip on them: a device on the I2C model that takes NCI frames, answers them, and raises its IRQ
 * pin while it has one to give; and the interrupt controller's line for the pins' summary. What is tested is the
 * NCI parsing, what the driver sends (nothing that stores anything), and that the chip is off afterwards.
 *
 *   nfc_driver_test SCENARIO          one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

#define I2C_DEVICE_SDA          34
#define I2C_DEVICE_SCL          35
#define I2C_DEVICE_ADDRESS      0x28
#include "i2c_device_model.h"

#define IRQ             37
#define VEN             67
#define DOWNLOAD        36
#define AS_FOUND        (2u << 2 | 3u)

extern char log_text[];

/* ---- the interrupt controller: one line, the pins' summary ------------------------------------------ */

static void (*attached)(void *, uint32_t);
static bool spi_masked = true;
static unsigned attaches, delivered;

static void
deliver(void)
{
	if (attached != NULL && !spi_masked && (model.intr_cfg[IRQ] & 1) && (model.intr_status[IRQ] & 1)) {
		delivered++;
		attached(NULL, 240);
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context __unused)
{
	if (intid != 240 || edge || attached != NULL) {
		return KERN_NAME_EXISTS;
	}
	attaches++;
	attached = handler;
	spi_masked = false;
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid __unused) { spi_masked = true; }
void gic_v3_spi_unmask(uint32_t intid __unused) { spi_masked = false; deliver(); }

/* ---- the chip ---------------------------------------------------------------------------------------- */

static uint8_t queue[1024];             /* the bytes of the frames it has to give, one after another */
static unsigned queued, taken;
static uint8_t command_in[64];
static unsigned command_length;
static char sent[1024];                 /* every command it was sent, in hex */
static bool nci_2;
static const uint8_t *tags[4];          /* the frames it sends when polled, one a poll */
static unsigned polls;
static bool active;                     /* a tag is activated */
static unsigned unread;                 /* polls asked for with a frame still to give */

static void
irq_line(bool high)
{
	if (high && !model.input[IRQ] && (model.intr_cfg[IRQ] & 1u << 4) && (model.intr_cfg[IRQ] & 3u << 2) == 1u << 2) {
		model.intr_status[IRQ] |= 1;
	}
	model.input[IRQ] = high;
	deliver();
}

static void
give(const uint8_t *frame)
{
	unsigned length = 3u + frame[2];

	memcpy(queue + queued, frame, length);
	queued += length;
	irq_line(true);
}
#define GIVE(...)       do { static const uint8_t f[] = { __VA_ARGS__ }; give(f); } while (0)

static void
chip_command(const uint8_t *c, unsigned length)
{
	for (unsigned i = 0; i < length; i++) {
		sprintf(sent + strlen(sent), "%02x", c[i]);
	}
	strcat(sent, " ");
	if (c[0] == 0x20 && c[1] == 0x00) {
		if (nci_2) {
			GIVE(0x40, 0x00, 0x01, 0x00);
			GIVE(0x60, 0x00, 0x0d, 0x02, 0x00, 0x20, 0x04, 0x08, 0xaa, 0xbb, 0xcc, 0xdd, 0x51, 0x11, 0x01, 0x2a);
		} else {
			GIVE(0x40, 0x00, 0x03, 0x00, 0x10, 0x00);
		}
	} else if (c[0] == 0x20 && c[1] == 0x01) {
		if (nci_2) {
			GIVE(0x40, 0x01, 0x01, 0x00);
		} else {
			GIVE(0x40, 0x01, 0x0a, 0x00, 0, 0, 0, 0, 0, 0x40, 0x11, 0x01, 0x22);
		}
	} else if (c[0] == 0x21 && c[1] == 0x03) {
		unread += taken < queued;
		GIVE(0x41, 0x03, 0x01, 0x00);
		if (polls < 4 && tags[polls] != NULL) {
			give(tags[polls]);
			active = tags[polls][1] == 0x05;
		}
		polls++;
	} else if (c[0] == 0x21 && c[1] == 0x06) {
		GIVE(0x41, 0x06, 0x01, 0x00);
		if (active) {
			active = false;
			GIVE(0x61, 0x06, 0x02, 0x00, 0x00);
		}
	}
}

static void
chip_written(uint8_t reg __unused, uint8_t value)
{
	if (command_length == 0) {
		command_in[command_length++] = device.number;   /* (the model takes a write's first byte for a register) */
	}
	command_in[command_length++] = value;
	if (command_length >= 3 && command_length == 3u + command_in[2]) {
		command_length = 0;
		chip_command(command_in, 3u + command_in[2]);
	}
}

static uint8_t
chip_read(uint8_t reg __unused)
{
	uint8_t byte = taken < queued ? queue[taken++] : 0;

	if (taken >= queued) {
		irq_line(false);
	}
	return byte;
}

static unsigned download_high;
static bool absent;                     /* nobody answers, whatever VEN is */

static void
pins_changed(void)
{
	bool on = (model.cfg[VEN] & 1u << 9) && (model.io[VEN] & 2);

	download_high += (model.cfg[DOWNLOAD] & 1u << 9) && (model.io[DOWNLOAD] & 2);
	device.absent = !on || absent;
	changed();
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	i2c_device_looked_at(address);
	return tlmm_model_rd(address);
}
void hakios_test_wr(vm_offset_t address, uint32_t value) { tlmm_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define DISCOVERY_MS 3000
#include "board/board.c"
#include "board/nfc.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

static void
phone(const char *name, const char *args)
{
	board = name;
	boot_args = args;
	fake_delay_divisor = 5;
	tlmm_model_at(hakios_board() != NULL ? hakios_board()->pins.tlmm : 0);
	model.cfg[I2C_DEVICE_SDA] = model.cfg[I2C_DEVICE_SCL] = AS_FOUND;
	model.after_write = pins_changed;
	device.written = chip_written;
	device.read = chip_read;
	device.absent = true;
	lines();
	device.was_sda = device.was_scl = true;
}

static void
run(void)
{
	hakios_nfc_init();
	WAIT_FOR(logged("nfc: done"), 15000);
	CHECK(logged("nfc: done"), "the thread did not end: %s", log_text);
}

/* what holds after every run */
static void
left_off(void)
{
	CHECK(!(model.io[VEN] & 2) && (model.cfg[VEN] & 1u << 9), "VEN is not driven low: %#x %#x", model.cfg[VEN], model.io[VEN]);
	CHECK(download_high == 0, "the firmware download pin was high");
	CHECK(device.driven_high == 0, "a line of the bus was driven high");
	CHECK(model.cfg[I2C_DEVICE_SDA] == AS_FOUND && model.cfg[I2C_DEVICE_SCL] == AS_FOUND, "the bus's pins are not as found");
	CHECK(model.intr_cfg[IRQ] == 0 && model.cfg[IRQ] == 0, "the IRQ pin is not as found");
	CHECK(model.elsewhere == 0, "accesses outside the pins' registers");
}

static void
off_by_default(void)
{
	phone("phone-nfc", "nfc=0");
	hakios_nfc_init();
	usleep(50000);
	hakios_nfc_quiesce();
	CHECK(model.writes == 0 && !logged("nfc:"), "nothing written or said: %s", log_text);
}

static void
board_without(void)
{
	phone("phone-cmd", "nfc=2");
	hakios_nfc_init();
	usleep(50000);
	CHECK(model.writes == 0 && logged("lists no \"nfc-nq\""), "refused and said: %s", log_text);
}

static void
version_nci_1(void)
{
	phone("phone-nfc", "nfc=1");
	run();
	CHECK(strcmp(sent, "20000100 200100 ") == 0, "sent: %s", sent);
	CHECK(logged("nfc: CORE_RESET_RSP status 0x00, NCI 1.x"), "%s", log_text);
	CHECK(logged("nfc: chip type 0x40, ROM 0x11, firmware 01.22"), "%s", log_text);
	CHECK(logged("nfc: chip off") && delivered > 0 && attaches == 1, "interrupts delivered %u: %s", delivered, log_text);
	left_off();
}

static void
version_nci_2(void)
{
	nci_2 = true;
	phone("phone-nfc", "nfc=1");
	run();
	CHECK(strcmp(sent, "20000100 2001020000 ") == 0, "sent: %s", sent);
	CHECK(logged("nfc: chip type 0x51, ROM 0x11, firmware 01.2a"), "%s", log_text);
	left_off();
}

static void
nobody_answers(void)
{
	absent = true;
	phone("phone-nfc", "nfc=2");
	run();
	CHECK(logged("nfc: CORE_RESET: the chip does not acknowledge at 0x28") && logged("nfc: chip off"), "%s", log_text);
	left_off();
}

static void
pin_in_use(void)
{
	phone("phone-nfc", "nfc=1");
	model.cfg[VEN] = 1u << 2;
	run();
	CHECK(model.writes == 0 && logged("gpio67 is in use as function 1"), "left alone: %s", log_text);
}

/* the summary line taken by another driver first (touch): NFC still gets its pin's, and a summary of nobody's is masked */
static unsigned other_calls;
static bool
other_client(void)
{
	other_calls++;
	return false;
}

static void
shared_line(void)
{
	phone("phone-nfc", "nfc=1");
	CHECK(hakios_tlmm_irq_add(other_client) == KERN_SUCCESS, "the first client");
	run();
	CHECK(attaches == 1 && other_calls > 0 && logged("nfc: chip type 0x40"), "one attach, both asked: %u %u", attaches, other_calls);
	spi_masked = false;
	attached(NULL, 240);
	CHECK(spi_masked, "nobody's summary is masked");
	left_off();
}

static void
quiesced_while_polling(void)
{
	phone("phone-nfc", "nfc=2");
	hakios_nfc_init();
	WAIT_FOR(logged("nfc: polling for"), 5000);
	hakios_nfc_quiesce();
	left_off();
}

static void
three_tags(void)
{
	static const uint8_t a[] = { 0x61, 0x05, 0x10, 1, 1, 2, 0x00, 0xff, 1, 9, 0x44, 0x00, 4, 0xde, 0xad, 0xbe, 0xef, 1, 0x00 };
	static const uint8_t b[] = { 0x61, 0x05, 0x13, 1, 2, 4, 0x01, 0xff, 1, 12, 11, 0xde, 0xad, 0xbe, 0xef, 0, 0, 0, 0, 0, 0, 0 };
	static const uint8_t v[] = { 0x61, 0x05, 0x11, 1, 1, 6, 0x06, 0xff, 1, 10, 0, 0, 0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 0xe0 };

	tags[0] = a;
	tags[1] = b;
	tags[2] = v;
	phone("phone-nfc", "nfc=2");
	run();
	CHECK(logged("nfc: tag: ISO14443-A, UID of 4 bytes") && logged("nfc: tag: ISO14443-B, UID of 4 bytes") &&
	    logged("nfc: tag: ISO15693, UID of 8 bytes") && logged("3 tags seen"), "%s", log_text);
	CHECK(unread == 0, "polled with RF_DEACTIVATE_NTF unread");
	CHECK(!logged("deadbeef") && !logged("de ad"), "the UID is not said");
	CHECK(strncmp(sent, "20000100 200100 21030703000101010601 21060100 21030703", 52) == 0, "sent: %s", sent);
	left_off();
}

/* frames cut short or lying about their lengths: no tag, nothing read past the end */
static void
parser(void)
{
	const char *kind = "";
	uint8_t a[] = { 0x61, 0x05, 0x0c, 1, 1, 2, 0x00, 0xff, 1, 5, 0x44, 0x00, 4, 0xde, 0xad };
	uint8_t d[] = { 0x61, 0x03, 0x0b, 1, 2, 0x00, 7, 0x44, 0x00, 4, 1, 2, 3, 4 };

	CHECK(tag_of(a, sizeof(a), &kind) == 0, "a UID longer than the parameters");
	a[9] = 40;
	CHECK(tag_of(a, sizeof(a), &kind) == 0, "parameters longer than the frame");
	CHECK(tag_of(a, 5, &kind) == 0 && tag_of(a, 2, &kind) == 0, "a short frame");
	CHECK(tag_of(d, sizeof(d), &kind) == 4 && strcmp(kind, "ISO14443-A") == 0, "a discover notification");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*scenario)(void); } all[] = {
		{ "off_by_default", off_by_default }, { "board_without", board_without }, { "version_nci_1", version_nci_1 },
		{ "version_nci_2", version_nci_2 }, { "nobody_answers", nobody_answers }, { "pin_in_use", pin_in_use },
		{ "shared_line", shared_line },
		{ "quiesced_while_polling", quiesced_while_polling }, { "three_tags", three_tags }, { "parser", parser },
	};

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (argc < 2) {
			puts(all[i].name);
		} else if (strcmp(argv[1], all[i].name) == 0) {
			all[i].scenario();
			printf("%s %s\n", failures ? "FAIL" : "ok  ", all[i].name);
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
