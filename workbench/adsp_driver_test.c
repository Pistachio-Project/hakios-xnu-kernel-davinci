/*
 * The audio DSP's bring-up and its link (drivers/board/adsp.c), compiled as it is into a host program, its parts
 * that need no TrustZone and no running DSP called one at a time: against a model of the doorbells (IPCC) and of
 * the shared memory with GLINK's queues and the DSP's items in it, the DSP's side of them played by the test. What
 * is tested: an answer the DSP gives to a request for an intent on one channel is not taken for the answer on
 * another that has its number on our side; an intent of the DSP's told again is known once, at its new size;
 * once the DSP says it has given up, nothing sent to it waits for an intent or an answer of its; what the DSP
 * writes reaches the log only as printable text; and the DSP's QRTR hello on a channel it has closed and opened
 * again is answered, as the first one was.
 *
 *   adsp_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"
volatile uint32_t hakios_screen_dark;      /* backlight.c's: the link threads, the UFS watcher and the bridge read it */

extern char log_text[];

/* ---- the made-up SoC's blocks (workbench/devices/phone-video: ipc { }) ---------------------------------------- */

#define IPCC_AT         0x00408000u
#define AOSS_AT         0x0c300000u
#define SMEM_BYTES      0x200000u

/* IPCC: the doorbells recorded, the one at the front named until it is cleared */
static uint32_t pending[16];
static unsigned pending_count;
static uint32_t aoss_regs[0x400 / 4];

static uint8_t *smem_bytes;                     /* the shared memory: the driver reads it as memory and through rd() */

static bool
in_smem(vm_offset_t address)
{
	return smem_bytes != NULL && address >= (vm_offset_t)smem_bytes && address < (vm_offset_t)smem_bytes + SMEM_BYTES;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (in_smem(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == IPCC_AT + 0x10) {                                /* (IPCC_RECEIVED) */
		return pending_count ? pending[0] : 0xffffffffu;
	}
	if (address >= AOSS_AT && address < AOSS_AT + 0x400) {
		return aoss_regs[(address - AOSS_AT) / 4];
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (in_smem(address)) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (address == IPCC_AT + 0x1c) {                                /* (IPCC_CLEAR): that one heard, the next named */
		for (unsigned i = 0; i < pending_count; i++) {
			if (pending[i] == value) {
				memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
				pending_count--;
				break;
			}
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) { }

/* the audio DSP's memory region, for a scenario that has step 5 write an image into it (else none) */
static uint8_t *dsp_region;
static vm_size_t dsp_region_bytes;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys __unused, vm_size_t size, unsigned int flags __unused)
{
	if (dsp_region != NULL && size == dsp_region_bytes) {
		return (vm_offset_t)dsp_region;
	}
	return size == SMEM_BYTES ? (vm_offset_t)smem_bytes : 0;
}

uint64_t kvtophys(vm_offset_t va) { return va; }

/* (what adsp.c calls elsewhere: these scenarios reach none of it, or nothing of it that answers) */
struct fake_lock hakios_aop_mailbox_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smem_alloc_lock = { PTHREAD_MUTEX_INITIALIZER };
void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }
/*
 * board/sm7150_rpmh.c's bandwidth votes, which adsp.c's scm() makes around every TrustZone call on an SM7150 (as Linux's
 * qcom_scm_bw_enable). The test is not built with the RPMh driver, so it had no definition and failed to link ("undefined
 * reference to hakios_rpmh_crypto_vote") since d62f52b1 added the votes. Here a vote is only counted and answered 0 (done):
 * a scenario that reaches TrustZone on an SM7150 can check that the crypto engine's vote was made and lowered again.
 */
int adsp_test_crypto_votes, adsp_test_ddr_votes;
int hakios_rpmh_crypto_vote(uint32_t vote __unused) { adsp_test_crypto_votes++; return 0; }
int hakios_rpmh_ddr_vote(uint32_t vote __unused, bool send __unused) { adsp_test_ddr_votes++; return 0; }
/* the small image's fw/ files a scenario puts there (step 2 looks there first), else none */
static struct { const char *name; const uint8_t *data; uint64_t size; } image_files[32];   /* (the Mi 9T's: adsp.mdt and 26 .bNN) */
const uint8_t *hakios_image_file(const char *dir __unused, const char *name, uint64_t *size, int *disk __unused)
{
	for (unsigned i = 0; i < sizeof(image_files) / sizeof(image_files[0]); i++) {
		if (image_files[i].name != NULL && strcmp(image_files[i].name, name) == 0) {
			*size = image_files[i].size;
			return image_files[i].data;
		}
	}
	return NULL;
}
struct hakios_battery_state;
void hakios_battery_report(const struct hakios_battery_state *state __unused) { }
void hakios_sound_dsp_up(void) { }
void hakios_sound_dsp_down(void) { }
void hakios_sound_quiesce(void) { }
void hakios_mic_dsp_up(void) { }
void hakios_mic_dsp_down(void) { }
/* board/imu.c's motion state, as adsp_see_hid=N feeds it: what was given (board/sensors_see_hid.h is tested for what it makes) */
struct test_motion {
	unsigned pushed, published, with_rates, closed;
	int32_t mg[3], rate[3];         /* the latest published sample */
};
static struct test_motion test_motion;
void
hakios_motion_push(const int32_t mg[3], const int32_t rate[3], bool publish)
{
	test_motion.pushed++;
	if (publish) {
		test_motion.published++;
		test_motion.with_rates += rate != NULL;
		for (unsigned i = 0; i < 3; i++) {
			test_motion.mg[i] = mg[i];
			test_motion.rate[i] = rate != NULL ? rate[i] : 0;
		}
	}
}
void hakios_motion_close(void) { test_motion.closed++; }
/* backlight.c's light-sensor input, as adsp_see_env's light gives it */
static struct { unsigned count; uint32_t mlx; char source[8]; } test_als;
void
hakios_als_report(uint32_t millilux, const char *source)
{
	test_als.count++;
	test_als.mlx = millilux;
	snprintf(test_als.source, sizeof(test_als.source), "%s", source);
}
/*
 * FastRPC's memory (board/sound.c's, behind the SMMU): a piece of the host's, 64 KB at a made-up address the test maps back from
 * (the DSP's view of it is test_dsp_address; what a "DSP" in a scenario reads and writes it by). A scenario sets how many
 * pages there are to be had (none: the SMMU refuses), and sees whether the memory was taken and given back.
 */
#define TEST_DSP_ADDRESS        0x310100000ull
static uint8_t *test_rpc_memory;
static bool test_rpc_refuse, test_rpc_held, test_rpc_stream;
static unsigned test_rpc_taken, test_rpc_given, test_rpc_faults;
void hakios_audio_dsp_fastrpc_stream(bool wanted) { test_rpc_stream = wanted; }
bool
hakios_audio_dsp_fastrpc_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	if (test_rpc_refuse || !test_rpc_stream) {
		return false;
	}
	if (test_rpc_memory == NULL) {
		test_rpc_memory = aligned_alloc(4096, 16 * 4096);
		memset(test_rpc_memory, 0xa5, 16 * 4096);       /* (what was there before: the call's memory must not keep it) */
	}
	test_rpc_taken++;
	test_rpc_held = true;
	*memory = (uintptr_t)test_rpc_memory;
	*dsp_address = TEST_DSP_ADDRESS;
	*bytes = 16 * 4096;
	return true;
}
void hakios_audio_dsp_fastrpc_memory_put(void) { test_rpc_given++; test_rpc_held = false; }
void hakios_audio_dsp_memory_faults(void) { test_rpc_faults++; }
void loader_return(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define __offsetof offsetof
#define VM_WIMG_IO 2
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
/*
 * Which audio DSP the board has: none of the test boards is the davinci (the SM7150's, adsp.c's sm7150_default() and with it the
 * defaults of adsp_see and adsp_see_hid), so a scenario says whether this one is (test_sm7150)
 */
static bool test_sm7150;
static bool
adsp_test_has(uint32_t feature)
{
	if (feature == HAKIOS_HAS_ADSP_SM7150 && test_sm7150) {
		return true;
	}
	return hakios_board_has(feature);
}
#define hakios_board_has adsp_test_has
#define get adsp_get
#include "board/adsp.c"
#undef get
#undef printf

/*
 * imu.c's sequence numbers and the interrupt controller's SPI attach, which adsp.c calls: counted here, and the attached
 * handlers kept so a scenario can ring a line the way the controller would (the link thread's wake-up is the interrupt's)
 */
static unsigned sense_bumps[HAKIOS_SENSE_COUNT], sense_kicks;
void hakios_sense_bump(enum hakios_sense sensor) { sense_bumps[sensor]++; }
void hakios_sense_kick(void) { sense_kicks++; }
struct test_spi { uint32_t intid; bool edge; void (*handler)(void *context, uint32_t intid); void *context; };
static struct test_spi test_spis[8];
static unsigned test_spi_n;
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	if (test_spi_n == 8) {
		return KERN_RESOURCE_SHORTAGE;
	}
	test_spis[test_spi_n++] = (struct test_spi){ intid, edge, handler, context };
	return KERN_SUCCESS;
}

static int failures;
static bool rpc_log_test = true;        /* (the FastRPC scenarios say every call; fastrpc_log_off turns it off, as the boot-arg does) */
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* the phone, with the driver's blocks where hakios_adsp_init() and the first steps put them, and no pauses */
static void
phone(void)
{
	board = "phone-video";
	boot_args = "";
	fake_delay_divisor = 5;
	aoss.phys = hakios_board()->ipc.aoss;
	ipcc.phys = hakios_board()->ipc.ipcc;
	/*
	 * Where the shared memory is and how big, as hakios_adsp_init() sets them from the SoC file's ipc { } (d62f52b1 made
	 * them variables for the SM7150's own map). Left 0, the driver asked ml_io_map_unmappable() for 0 bytes, got no
	 * mapping, and every scenario failed at "the driver finds GLINK's items".
	 */
	smem_phys_v = hakios_board()->ipc.smem;
	smem_size_v = SMEM_BYTES;
	need(&aoss);                           /* (as steps 3 and 7 leave them) */
	need(&ipcc);
	pause_ms = 0;
	new_from = ~0u;
	step = 9;
}

/* ---- the shared memory, laid out as a boot loader does (workbench/smem_test.c) ---------------------------- */

#define TABLE           (SMEM_BYTES - 0x1000u)
#define OURS_WITH_ADSP  0x10000u                /* the partition of processors 0 and 2 */
static unsigned partitions;

static void
smem_partition_at(uint32_t offset, uint32_t size, uint16_t one, uint16_t other)
{
	struct smem_table_entry entry = { .offset = offset, .size = size, .host0 = one, .host1 = other, .cacheline = 64 };
	struct smem_partition header = { .magic = "$PRT", .host0 = one, .host1 = other, .size = size,
		                         .free_uncached = sizeof(header), .free_cached = size };
	struct smem_table table;

	memcpy(smem_bytes + TABLE + sizeof(table) + partitions * sizeof(entry), &entry, sizeof(entry));
	memcpy(&table, smem_bytes + TABLE, sizeof(table));
	table.count = ++partitions;
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	memcpy(smem_bytes + offset, &header, sizeof(header));
}

/* an item of the partition of us and the DSP, `length` bytes, from the bottom; where its bytes are */
static uint32_t
smem_item_made(uint16_t item, const void *data, uint32_t length)
{
	struct smem_partition header;
	uint32_t padded = (length + 7) & ~7u;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = item, .size = padded, .padding_data = (uint16_t)(padded - length) };
	uint32_t where;

	memcpy(&header, smem_bytes + OURS_WITH_ADSP, sizeof(header));
	where = OURS_WITH_ADSP + header.free_uncached + sizeof(entry);
	memcpy(smem_bytes + OURS_WITH_ADSP + header.free_uncached, &entry, sizeof(entry));
	if (data != NULL) {
		memcpy(smem_bytes + where, data, length);
	}
	header.free_uncached += sizeof(entry) + padded;
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	return where;
}

static void
shared_memory(void)
{
	struct smem_table table = { .magic = "$TOC", .version = 1 };

	smem_bytes = aligned_alloc(4096, SMEM_BYTES);
	memset(smem_bytes, 0, SMEM_BYTES);
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	smem_partition_at(OURS_WITH_ADSP, 0x40000, SMEM_US, SMEM_ADSP);
}

/* GLINK's descriptor and two queues of 4K, found by the driver as step 8 finds them */
#define QUEUE_BYTES     0x1000u
static uint32_t descriptor_at, ours_at, theirs_at, ours_read;

static uint32_t
smem_u32(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, smem_bytes + offset, 4);
	return value;
}

static void
smem_set_u32(uint32_t offset, uint32_t value)
{
	memcpy(smem_bytes + offset, &value, 4);
}

static void
glink_queues(void)
{
	descriptor_at = smem_item_made(ITEM_GLINK_DESCRIPTOR, NULL, 32);
	ours_at = smem_item_made(ITEM_GLINK_OUR_QUEUE, NULL, QUEUE_BYTES);
	theirs_at = smem_item_made(ITEM_GLINK_THEIR_QUEUE, NULL, QUEUE_BYTES);
	CHECK(glink_find(), "the driver finds GLINK's items");
	ours_read = 0;
}

/* a message of the DSP's into its queue, padded to eight, and its head moved (under the link's lock: a sender pumps) */
static void
dsp_says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { command, param1, param2 };
	uint32_t head;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_THEIR_HEAD);
	head += glink_queue_put(smem_bytes + theirs_at, QUEUE_BYTES, head, &message, sizeof(message), more, more_length);
	smem_set_u32(descriptor_at + GLINK_THEIR_HEAD, head % QUEUE_BYTES);
	lck_mtx_unlock(&glink_lock);
}

static void
dsp_opens(uint16_t channel, const char *name, uint32_t name_length)
{
	char padded[64] = { 0 };

	memcpy(padded, name, name_length);
	dsp_says(GLINK_OPEN, channel, name_length, padded, (name_length + 7) & ~7u);
}

/* a whole packet of the DSP's on its channel into our intent */
static void
dsp_sends(uint16_t channel, uint32_t intent, const void *data, uint32_t length)
{
	uint8_t more[512] = { 0 };
	uint32_t words[2] = { length, 0 };

	memcpy(more, words, sizeof(words));
	memcpy(more + 8, data, length);
	dsp_says(GLINK_DATA, channel, intent, more, 8 + length);
}

/* what the driver makes of it all */
static void
pump(void)
{
	lck_mtx_lock(&glink_lock);
	glink_pump();
	lck_mtx_unlock(&glink_lock);
}

/* our messages the DSP has not read yet, read now: how many of each command, and the last of each */
static struct glink_message last_of[16];
/* the data messages read, whole (up to 160 bytes of each), in order, for a scenario that looks at what we said */
static struct {
	uint32_t length;
	uint8_t data[160];
} sent[128];
static unsigned sent_count;

static void
dsp_reads(unsigned counts[16])
{
	uint32_t head;

	memset(counts, 0, 16 * sizeof(counts[0]));
	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 };

		glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA) {
			glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 8, words, sizeof(words));
			if (sent_count < sizeof(sent) / sizeof(sent[0])) {
				sent[sent_count].length = words[0];
				glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 16, sent[sent_count].data,
				    words[0] < sizeof(sent[0].data) ? words[0] : (uint32_t)sizeof(sent[0].data));
				sent_count++;
			}
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		ours_read = glink_queue_after(ours_read, (uint32_t)glink_message_length(&message, words[0]), QUEUE_BYTES);
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
}

/* the link as step 9 takes it up, without its thread */
static void
link_taken_up(void)
{
	glink.features = GLINK_INTENT_REUSE;
	glink.up = true;
}

/* a channel of ours opened both ways: the DSP's open (as its number `theirs') and its acknowledgement of ours */
static void
channel_opened(unsigned c, uint16_t theirs)
{
	unsigned counts[16];

	dsp_opens(theirs, glink.channel[c].name, (uint32_t)strlen(glink.channel[c].name) + 1);
	pump();
	dsp_says(GLINK_OPEN_ACK, (uint16_t)glink.channel[c].ours, 0, NULL, 0);
	pump();
	dsp_reads(counts);
	CHECK(glink.channel[c].open, "\"%s\" is open", glink.channel[c].name);
}

/* nothing in the log a terminal would take for anything but text */
static bool
log_printable(void)
{
	for (const char *c = log_text; *c != 0; c++) {
		if (*c != '\n' && (*c < 0x20 || *c > 0x7e)) {
			return false;
		}
	}
	return true;
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* a message sent on a channel on a thread of its own, as the sound's and the battery's threads send */
static struct {
	struct glink_channel *channel;
	uint32_t length;
	int error;
	volatile bool done;
	uint64_t took_ms;
} sending;

static void *
send_thread(void *parameter __unused)
{
	static uint8_t data[0x800];
	uint64_t began = mach_absolute_time();

	sending.error = glink_send(sending.channel, data, sending.length);
	sending.took_ms = (mach_absolute_time() - began) / 1000000;
	__atomic_store_n(&sending.done, true, __ATOMIC_RELEASE);
	return NULL;
}

static pthread_t
send_begun(unsigned c, uint32_t length)
{
	pthread_t thread;

	sending.channel = &glink.channel[c];
	sending.length = length;
	sending.done = false;
	pthread_create(&thread, NULL, send_thread, NULL);
	return thread;
}

/*
 * Each side names a channel by its own number, and the DSP answers our request for an intent with its own (Linux's
 * qcom_glink_handle_intent_req_ack() looks the number up among the remote's): the DSP's "PMIC_RTR_ADSP_APPS" is its
 * channel 1, our "IPCRTR" ours 1. Its refusal of an intent on its channel 1 is not the answer to the request
 * "IPCRTR" waits on: that send goes on waiting, and goes out once the DSP grants it its intent.
 */
static void
intent_answer_own_channel(void)
{
	unsigned counts[16] = { 0 };
	uint32_t intent[2] = { 0x800, 9 };
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_PMIC, 1);
	channel_opened(CHANNEL_QRTR, 7);
	CHECK(glink.channel[CHANNEL_QRTR].ours == 1 && glink.channel[CHANNEL_PMIC].theirs == 1, "the numbers as said");

	thread = send_begun(CHANNEL_QRTR, 0x100);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_INTENT_REQUEST] == 1 && last_of[GLINK_INTENT_REQUEST].param1 == 1, "IPCRTR asks for an intent");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 1, 0, NULL, 0);                     /* (the DSP's channel 1: the PMIC's) */
	usleep(100000);
	CHECK(!__atomic_load_n(&sending.done, __ATOMIC_ACQUIRE), "the send on IPCRTR goes on waiting: it returned %d",
	    sending.error);
	dsp_says(GLINK_INTENT_REQUEST_ACK, 7, 1, NULL, 0);                     /* (its channel 7: IPCRTR) */
	dsp_says(GLINK_INTENT, 7, 1, intent, sizeof(intent));
	pthread_join(thread, NULL);
	CHECK(sending.error == 0, "and goes out into the intent granted: %d", sending.error);
	dsp_reads(counts);
	CHECK(counts[GLINK_DATA] == 1 && last_of[GLINK_DATA].param2 == 9, "%u data, into intent %u", counts[GLINK_DATA],
	    last_of[GLINK_DATA].param2);
}

/*
 * The DSP says it has given up while the link runs: a message to it then fails at once, instead of waiting five
 * seconds for an intent a dead DSP never gives, and a question over APR is not waited on for an answer that never
 * comes; the link is taken down, its thread ending.
 */
static void
dsp_gives_up(void)
{
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 1 };
	uint32_t intent[2] = { 0x200, 3 }, item_at;
	uint64_t began;
	thread_t thread;
	pthread_t sender;
	bool answered;

	phone();
	shared_memory();
	memcpy(item.entry[0].name, "slave-kernel", 12);
	item.entry[0].value = DSP_READY;
	item_at = smem_item_made(ITEM_SMP2P_THEIRS, &item, sizeof(item));
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	channel_opened(CHANNEL_QRTR, 5);
	dsp_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));                  /* (one intent for APR, none for IPCRTR) */
	pump();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	usleep(100000);                         /* (the thread has read the item as it was) */
	smem_set_u32(item_at + SMP2P_AT_VALUE(0), DSP_READY | DSP_FATAL);
	WAIT_FOR(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), 2000);
	CHECK(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), "the link's thread sees it: %s", log_text);

	sender = send_begun(CHANNEL_QRTR, 0x40);
	pthread_join(sender, NULL);
	CHECK(sending.error == ENOTCONN, "a message to a DSP that has given up is not sent: %d", sending.error);
	CHECK(sending.took_ms < 300, "and not waited for: %llu ms", (unsigned long long)sending.took_ms);

	began = mach_absolute_time();
	answered = hakios_adsp_apr(APR_SVC_ADSP_CORE, 0, 0, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 5000, NULL);
	CHECK(!answered && mach_absolute_time() - began < 300000000ull, "a question over APR is not waited on: %llu ms",
	    (unsigned long long)(mach_absolute_time() - began) / 1000000);
	link_stop();
	CHECK(!link_runs && !glink.up, "the link is down, its thread ended");
}

/*
 * With the GLINK interrupt trusted, an announcement during the last look is looked for at once, LINK_SAID_LOOKS_MAX times in a row
 * and then the 1 ms wait; a look with nothing announced takes the doubling wait; adsp_poll=1 keeps the 1 ms wait
 */
static void
link_said_looks_test(void)
{
	uint32_t idle_us = 1000, woken = link_waits_woken;

	link_irq_attached = true;
	link_irq_glink = 1;
	link_irq_misses = 0;
	link_last_timed_out = false;
	for (unsigned i = 0; i < LINK_SAID_LOOKS_MAX; i++) {
		link_kicked = true;
		link_nap(&idle_us, false);
	}
	CHECK(link_waits_woken == woken && link_said_looks == LINK_SAID_LOOKS_MAX && idle_us == 1000,
	    "the looks at once (not waits): woken %u, count %u, idle %u", link_waits_woken - woken, link_said_looks, idle_us);
	link_kicked = true;
	link_nap(&idle_us, false);
	CHECK(link_waits_woken == woken + 1 && link_said_looks == 0 && idle_us == 1000,
	    "the bound: the 1 ms wait, and the count starts again");
	link_nap(&idle_us, false);
	CHECK(idle_us == 2000, "nothing announced: the doubling wait: %u", idle_us);
	link_poll = 1;
	link_kicked = true;
	link_nap(&idle_us, false);
	CHECK(idle_us == 1000 && link_said_looks == 0, "adsp_poll=1: the 1 ms wait as before");
	link_poll = 0;
}

static void *
kick_during_wait(void *unused)
{
	(void)unused;
	usleep(5000);
	link_kicked = true;
	thread_wakeup((event_t)&link_kick_event);
	return NULL;
}

/*
 * A wait that a kick ends is a wait of its own: the kick is taken with it, so the look after finds the announcement and the next
 * look with nothing announced takes the busy backstop (10 ms), not the immediate look again
 */
static void
link_woken_then_busy(void)
{
	uint32_t idle_us = 50000;
	pthread_t kicker;

	link_irq_attached = true;
	link_irq_glink = 1;
	link_irq_misses = 0;
	link_last_timed_out = false;
	link_said_looks = 0;
	link_kicked = false;
	pthread_create(&kicker, NULL, kick_during_wait, NULL);
	link_nap(&idle_us, false);
	pthread_join(kicker, NULL);
	CHECK(!link_kicked && link_said_looks == 0, "the kick that woke the wait is taken: %d, count %u", link_kicked, link_said_looks);
	link_nap(&idle_us, true);
	CHECK(idle_us == LINK_BUSY_BACKSTOP_US && link_said_looks == 0, "a busy look after a woken wait waits the backstop: %u", idle_us);
}

/*
 * The link's thread attaches the GLINK and SMP2P interrupts (edge), and a GLINK one wakes it: the thread takes it as its
 * wake-up, not a poll's look (the link's idle wait is the backstop)
 */
static void
link_interrupts(void)
{
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	WAIT_FOR(test_spi_n == 2, 2000);
	CHECK(test_spi_n == 2 && test_spis[0].intid == ADSP_IRQ_GLINK_SPI + 32 && test_spis[1].intid == ADSP_IRQ_SMP2P_SPI + 32 &&
	    test_spis[0].edge && test_spis[1].edge, "GLINK and SMP2P attached, on the edge: %u", test_spi_n);
	CHECK(link_irq_attached, "the link waits on them");
	test_spis[0].handler(test_spis[0].context, ADSP_IRQ_GLINK_SPI + 32);
	WAIT_FOR(link_irq_taken == 1, 2000);
	CHECK(link_irq_taken == 1 && link_irq_glink == 1, "the GLINK line taken: %u", link_irq_taken);
	link_stop();
}

/* the sensors' events bump the sequence numbers backboardd's waits block on (imu.c), and a change of the flags kicks them all */
static void
sense_wakes(void)
{
	const int32_t mag[3] = { 1, 2, 3 };

	env_prox(NULL, true, true);
	CHECK(sense_bumps[HAKIOS_SENSE_PROX] == 1 && sense_bumps[HAKIOS_SENSE_MAG] == 0, "a proximity change bumps its sensor only: %u",
	    sense_bumps[HAKIOS_SENSE_PROX]);
	env_mag(NULL, mag);
	CHECK(sense_bumps[HAKIOS_SENSE_MAG] == 1, "a magnetometer sample bumps its sensor: %u", sense_bumps[HAKIOS_SENSE_MAG]);
	see_flags_said = ~0u;                   /* (not what the flags say now: a change) */
	see_flags_check();
	CHECK(sense_kicks == 1, "a change of the flags kicks every sensor: %u", sense_kicks);
}

/* what the DSP writes -- its last words, its entries' names, the channels it opens -- reaches the log as text */
static void
dsp_text_filtered(void)
{
	static const char words[] = "fatal\x1b[2J\r\nerr:\x07";
	static const char channel[] = "\x1b[31mDIAG\x07";
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 2 };

	phone();
	shared_memory();
	smem_item_made(ITEM_CRASH_REASON, words, sizeof(words));
	show_crash_reason();
	CHECK(logged("\"fatal?[2J??err:?\""), "the last words, every byte that is not text a '?': %s", log_text);

	memcpy(item.entry[0].name, "slave-kernel", 12);
	memcpy(item.entry[1].name, "\x1b]0;owned\x07\x1b[Kabc", 16);    /* (no zero: sixteen bytes of name) */
	show_words("the DSP's item", &item);
	CHECK(logged("slave-kernel = 0;") && logged(" ?]0;owned??[Kabc = 0;"), "the entries' names: %s", log_text);

	glink_queues();
	dsp_opens(9, channel, sizeof(channel));
	CHECK(step_queues(), "step 8 reads the DSP's queue");
	CHECK(logged("open 9 0xb ?[31mDIAG?"), "a channel's name in the DSP's queue: %s", log_text);
	link_taken_up();
	pump();
	CHECK(logged("the DSP opens \"?[31mDIAG?\" as its channel 9: left unanswered"), "a channel nobody here speaks: %s", log_text);
	CHECK(log_printable(), "nothing but text in the log");
}

/* the DSP's QRTR hello, from its node's control port to ours, on its channel `theirs' into our first intent */
static void
dsp_hello(uint16_t theirs)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} hello = { { 1, QRTR_HELLO, 5, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { QRTR_HELLO } };

	dsp_sends(theirs, 1, &hello, sizeof(hello));
}

/*
 * The DSP closes "IPCRTR" and opens it again -- the driver takes it up afresh, our open and our intents again --
 * and its router, on a channel new to it, says hello again, as it did on the first: that hello is answered as the
 * first was. Left unanswered, the DSP's router never takes us for a node that is there, and tells nothing more.
 */
static void
qrtr_hello_again(void)
{
	uint32_t intent[2] = { 0x800, 9 };
	unsigned counts[16] = { 0 }, answered = 0;
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	for (uint16_t session = 0; session < 2; session++) {
		uint16_t theirs = (uint16_t)(5 + session);

		channel_opened(CHANNEL_QRTR, theirs);
		dsp_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		dsp_hello(theirs);
		for (unsigned waited = 0; counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
			usleep(5000);
			dsp_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: the DSP's hello answered: %u data", session, counts[GLINK_DATA]);
		answered += counts[GLINK_DATA];
		counts[GLINK_DATA] = 0;
		dsp_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 1000);
		dsp_reads(counts);
		CHECK(counts[GLINK_CLOSE] == 1, "session %u: closed from our side too", session);
		dsp_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	CHECK(answered == 2, "both hellos answered: %u", answered);
	CHECK(qrtr_hellos == 2, "two hellos heard: %u", qrtr_hellos);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/*
 * The DSP tells of an intent of its again, under the number of one we know (its size now another): the one we
 * know is that intent, told anew, not a second beside it -- even when a place before it is free, the DSP having
 * taken back another intent. Kept twice, the old size stays, and a message too long for the intent as it is now
 * goes into it: the DSP drops it.
 */
static void
intent_told_again(void)
{
	uint32_t two[4] = { 0x100, 5, 0x1000, 6 }, again[2] = { 0x80, 6 };
	unsigned counts[16] = { 0 }, known = 0;
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	dsp_says(GLINK_INTENT, 4, 2, two, sizeof(two));
	dsp_says(GLINK_DONE, 4, 5, NULL, 0);                                   /* (its intent 5 taken back) */
	dsp_says(GLINK_INTENT, 4, 1, again, sizeof(again));                    /* (its intent 6, of 0x80 bytes now) */
	pump();
	for (unsigned n = 0; n < sizeof(glink.channel[CHANNEL_APR].their_intents) / sizeof(glink.channel[CHANNEL_APR].their_intents[0]);
	    n++) {
		known += glink.channel[CHANNEL_APR].their_intents[n].there;
	}
	CHECK(known == 1, "one intent of the DSP's known: %u", known);

	thread = send_begun(CHANNEL_APR, 0x200);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_DATA] == 0, "nothing sent into intent %u, of 0x80 bytes now", last_of[GLINK_DATA].param2);
	CHECK(counts[GLINK_INTENT_REQUEST] == 1, "an intent asked for instead");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 4, 0, NULL, 0);
	pthread_join(thread, NULL);
	CHECK(sending.error == ENOBUFS, "and not sent when the DSP refuses it: %d", sending.error);
}

/*
 * Step 2 with an image shaped as the Mi 9T's adsp.mdt (8860 bytes: the ELF header's segment, the hashes', 26 loaded segments
 * with flag bit 27, QCOM_MDT_RELOCATABLE, linked from 0x93c00000; its region is 0x95700000 + 0x2600000): the run of
 * 2025-11-25 (logs/181903) stopped here because every segment lay outside the region. Three loaded segments here, the
 * last memory only (as the phone's b27, which has no file): each is put at its distance from the lowest, and the image
 * the region's whole size. Then the same with one segment not relocatable: it must be refused, not loaded elsewhere.
 */
static uint8_t relocatable_mdt[52 + 5 * 32 + 64], segment_a[0x100], segment_b[0x80];

static void
relocatable_header(uint32_t flags_b)
{
	const struct elf_segment table[5] = {
		{ 0, 0, 0, 0, 52 + 5 * 32, 0, 0x07000000u, 0 },                                 /* the ELF header and table */
		{ 0, 52 + 5 * 32, 0, 0x96200000u, 64, 0x1000, 0x02200000u, 0x1000 },              /* the hashes */
		{ MDT_LOAD, 0x1000, 0x93c00000u, 0x93c00000u, sizeof(segment_a), 0x14000, 0x08000005u, 0x1000 },
		{ MDT_LOAD, 0x20000, 0x93c14000u, 0x93c14000u, sizeof(segment_b), 0x18000, flags_b, 0x1000 },
		{ MDT_LOAD, 0, 0x95ad6000u, 0x95ad6000u, 0, 0x72a000, 0x08000004u, 0x1000 },       /* memory only */
	};

	memset(relocatable_mdt, 0, sizeof(relocatable_mdt));
	memcpy(relocatable_mdt, "\177ELF\1\1", 6);
	relocatable_mdt[28] = 52;                       /* e_phoff */
	relocatable_mdt[42] = 32;                       /* e_phentsize */
	relocatable_mdt[44] = 5;                        /* e_phnum */
	memcpy(relocatable_mdt + 52, table, sizeof(table));
	image_files[0] = (typeof(image_files[0])){ "adsp.mdt", relocatable_mdt, sizeof(relocatable_mdt) };
	image_files[1] = (typeof(image_files[0])){ "adsp.b02", segment_a, sizeof(segment_a) };
	image_files[2] = (typeof(image_files[0])){ "adsp.b03", segment_b, sizeof(segment_b) };
}

static void
relocatable_image(void)
{
	phone();
	adsp_memory = 0x95700000u;
	adsp_memory_size = 0x2600000u;
	step = 2;
	relocatable_header(0x08000006u);
	CHECK(step_firmware(), "a relocatable image is taken");
	CHECK(image_base == 0x93c00000u, "it is linked at %#x", image_base);
	CHECK(image.segments == 3, "three segments to load: %u", image.segments);
	CHECK(image.segment[0].at == 0 && image.segment[1].at == 0x14000 && image.segment[2].at == 0x1ed6000,
	    "each at its distance from the lowest: %#x %#x %#x", image.segment[0].at, image.segment[1].at, image.segment[2].at);
	CHECK(image.size == 0x2600000u, "the image is the region's whole size: %#x", image.size);
	CHECK(logged("a relocatable image linked at 0x93c00000 is loaded at 0x95700000"), "the step says where");

	relocatable_header(0x00000006u);                /* one loaded segment without the flag */
	CHECK(!step_firmware(), "an image relocatable only in part is refused (Linux would relocate it all: not guessed here)");
}

/*
 * Steps 2 and 5 with the Mi 9T's adsp.mdt exactly as the phone has it (firmware/davinci/fw/adsp.mdt, 8860 bytes; its table
 * copied below, entry for entry): 28 segments, the ELF header's, the hashes' (7912 bytes, p_offset 0x1000: their place in the
 * unsplit ELF, while in the .mdt they follow the 948 bytes of header and table) and 26 loaded ones with flag bit 27, linked
 * from 0x93c00000, the last memory only; the region 0x95700000 + 0x2600000. The run of 2026-12-12 (logs/160246-run.log)
 * stopped at step 2 with "not what TrustZone takes ... the header 948 and the hashes 7912": board/mdt.h wanted the hashes'
 * p_offset to be 948. Here step 2 must take the image, all of the region, and step 5 must write it: three segments end
 * inside a word of eight bytes (b11, b12, b22), which step 5 refused before; the bytes after them must be left as they were
 * (nobody's), and what a segment has beyond its file must be zeroes. The segments' contents are made up (a pattern of their
 * own each), the hashes too: what TrustZone thinks of them is for the phone.
 */
static const struct elf_segment mi9t_table[28] = {
	{ 0, 0x0, 0x0, 0x0, 0x3b4, 0x0, 0x7000000, 0x0 },
	{ 0, 0x1000, 0x96200000, 0x96200000, 0x1ee8, 0x2000, 0x2200000, 0x1000 },
	{ 1, 0x3000, 0xf0100000, 0x93c00000, 0x13a0c, 0x14000, 0x8000005, 0x100000 },
	{ 1, 0x17000, 0xf0114000, 0x93c14000, 0x17f04, 0x18000, 0x8000006, 0x1000 },
	{ 1, 0x2f000, 0xf012c000, 0x93c2c000, 0x1cd7fc, 0x1ce000, 0x8000005, 0x1000 },
	{ 1, 0x1fd000, 0xf02fa000, 0x93dfa000, 0x1a0ea4, 0x480000, 0x8000006, 0x1000 },
	{ 1, 0x39e000, 0xf077a000, 0x9427a000, 0xb78, 0x1000, 0x8000006, 0x1000 },
	{ 1, 0x39f000, 0xf077b000, 0x9427b000, 0x17fc, 0x2000, 0x8000004, 0x1000 },
	{ 1, 0x3a1000, 0xf0000000, 0x9427d000, 0x6514, 0x6520, 0x8000005, 0x1000 },
	{ 1, 0x3a7520, 0xf0006520, 0x94283520, 0x29a54, 0x29ae0, 0x8000006, 0x1000 },
	{ 1, 0x3d1000, 0xf0030000, 0x942ad000, 0x1b55c, 0x1c000, 0x8000005, 0x1000 },
	{ 1, 0x3ed000, 0xe3add000, 0x942c9000, 0x52, 0x52, 0x8000004, 0x1000 },
	{ 1, 0x3ee000, 0xe3ad4000, 0x942ca000, 0x5bd5, 0x5bd5, 0x8000004, 0x1000 },
	{ 1, 0x3f4000, 0xe3ada000, 0x942d0000, 0x2e40, 0x2e40, 0x8000004, 0x1000 },
	{ 1, 0x3f7000, 0xe3dd3000, 0x942d3000, 0x2d000, 0x2d000, 0x8000004, 0x1000 },
	{ 1, 0x424000, 0xb2100000, 0x94300000, 0x1c55c4, 0x1c6000, 0x8000005, 0x1000 },
	{ 1, 0x5ea000, 0xb22c6000, 0x944c6000, 0x7004, 0x60e000, 0x8000006, 0x1000 },
	{ 1, 0x5f2000, 0xb28d4000, 0x94ad4000, 0x364e, 0x4000, 0x8000004, 0x1000 },
	{ 1, 0x5f6000, 0xb2000000, 0x94ad8000, 0xdd18, 0x336c0, 0x8000006, 0x1000 },
	{ 1, 0x6046c0, 0xb20336c0, 0x94b0b6c0, 0xcfb4, 0xcfc0, 0x8000006, 0x1000 },
	{ 1, 0x611680, 0xb2040680, 0x94b18680, 0x5e168, 0x5e980, 0x8000005, 0x1000 },
	{ 1, 0x670000, 0xe0a77000, 0x94b77000, 0x7bc80, 0x7bc80, 0x8000004, 0x1000 },
	{ 1, 0x6ec000, 0xe3ade000, 0x94bf3000, 0xe4, 0xe4, 0x8000004, 0x1000 },
	{ 1, 0x6ed000, 0xb0000000, 0x94c00000, 0x9aef20, 0x9af000, 0x8000005, 0x1000 },
	{ 1, 0x109c000, 0xb09af000, 0x955af000, 0x882a0, 0x4f9000, 0x8000006, 0x1000 },
	{ 1, 0x1125000, 0xb0ea8000, 0x95aa8000, 0xe68, 0x1000, 0x8000006, 0x1000 },
	{ 1, 0x1126000, 0xb0ea9000, 0x95aa9000, 0x2cc10, 0x2d000, 0x8000004, 0x1000 },
	{ 1, 0x1153000, 0xb0ed6000, 0x95ad6000, 0x0, 0x72a000, 0x8000004, 0x1000 },
};
static uint8_t mi9t_mdt[52 + 28 * 32 + 0x1ee8];
static char mi9t_names[28][16];

static uint8_t
mi9t_byte(uint32_t segment, uint32_t at)
{
	return (uint8_t)(segment * 37 + at * 13 + (at >> 8) + 1);
}

static void
mi9t_image(void)
{
	const uint32_t base = 0x93c00000u, gap = 0xa5;
	unsigned files = 1;

	phone();
	adsp_memory = 0x95700000u;
	adsp_memory_size = 0x2600000u;
	step = 2;
	memset(mi9t_mdt, 0, sizeof(mi9t_mdt));
	memcpy(mi9t_mdt, "\177ELF\1\1\1", 7);
	mi9t_mdt[16] = 2;                               /* e_type: EXEC */
	mi9t_mdt[28] = 52;                              /* e_phoff */
	mi9t_mdt[42] = 32;                              /* e_phentsize */
	mi9t_mdt[44] = 28;                              /* e_phnum */
	memcpy(mi9t_mdt + 52, mi9t_table, sizeof(mi9t_table));
	memset(mi9t_mdt + 52 + sizeof(mi9t_table), 0x5a, 0x1ee8);      /* (the hashes and certificates, made up) */
	CHECK(sizeof(mi9t_mdt) == 8860, "the header file is the phone's size: %zu", sizeof(mi9t_mdt));
	memset(image_files, 0, sizeof(image_files));
	image_files[0] = (typeof(image_files[0])){ "adsp.mdt", mi9t_mdt, sizeof(mi9t_mdt) };
	for (uint32_t i = 2; i < 28; i++) {
		uint8_t *data;

		if (mi9t_table[i].file_size == 0) {
			continue;
		}
		data = malloc(mi9t_table[i].file_size);
		for (uint32_t b = 0; b < mi9t_table[i].file_size; b++) {
			data[b] = mi9t_byte(i, b);
		}
		snprintf(mi9t_names[i], sizeof(mi9t_names[i]), "adsp.b%02u", i);
		image_files[files++] = (typeof(image_files[0])){ mi9t_names[i], data, mi9t_table[i].file_size };
	}

	CHECK(step_firmware(), "the phone's image is taken: %s", log_text);
	CHECK(!logged("not what TrustZone takes"), "and not refused as before");
	CHECK(image_base == base, "it is linked at %#x", image_base);
	CHECK(image.segments == 26, "26 segments to load: %u", image.segments);
	CHECK(image.size == 0x2600000u, "the image is the region's whole size: %#x", image.size);
	CHECK(image.header == mi9t_mdt && image.header_size == 8860, "TrustZone is handed the whole header file, as it is");
	for (unsigned s = 0; s < image.segments && s < 26; s++) {
		CHECK(image.segment[s].at == mi9t_table[s + 2].paddr - base, "segment %u at its distance from the lowest: %#x", s + 2,
		    image.segment[s].at);
	}
	CHECK(logged("a header of 8860 bytes (7912 of hashes), 26 segments"), "the step says so: %s", log_text);

	/* step 5: the image written into a region of ours, every byte of it marked first */
	dsp_region_bytes = adsp_memory_size;
	dsp_region = malloc(dsp_region_bytes);
	memset(dsp_region, gap, dsp_region_bytes);
	step = 5;
	CHECK(step_image(), "step 5 writes the image: %s", log_text);
	CHECK(logged("26 segments,") && logged("read back, 0 words of eight bytes differ"), "and reads it back: %s", log_text);
	for (uint32_t i = 2; i < 28; i++) {
		const struct elf_segment *t = &mi9t_table[i];
		const uint8_t *at = dsp_region + (t->paddr - base);
		uint32_t bad = 0;

		for (uint32_t b = 0; b < t->memory_size; b++) {
			bad += at[b] != (b < t->file_size ? mi9t_byte(i, b) : 0);
		}
		CHECK(bad == 0, "segment %u: its file, then zeroes (%u bytes wrong)", i, bad);
	}
	/* the bytes after the segments that end inside a word: nobody's, left as they were */
	CHECK(dsp_region[0x942c9000u + 0x52 - base] == gap && dsp_region[0x942c9000u + 0x57 - base] == gap, "after b11");
	CHECK(dsp_region[0x942ca000u + 0x5bd5 - base] == gap, "after b12");
	CHECK(dsp_region[0x94bf3000u + 0xe4 - base] == gap, "after b22");
	dsp_region = NULL;
}


/* ---- what the DSP's sensor domain may wait for: channels, services of ours, SMP2P entries ---------------------- */

/* the link's thread up and "IPCRTR" open, with 24 intents of the DSP's for what we say: the DSP's channel 5 */
static void
services_link(thread_t *thread)
{
	struct {
		uint32_t pairs[48];
	} intents;

	for (unsigned i = 0; i < 24; i++) {
		intents.pairs[2 * i] = 0x800;
		intents.pairs[2 * i + 1] = 20 + i;
	}
	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	sent_count = 0;
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, thread) == KERN_SUCCESS, "the link's thread");
	channel_opened(CHANNEL_QRTR, 5);
	dsp_says(GLINK_INTENT, 5, 24, &intents, sizeof(intents));
}

/* what we said so far, read; waits until `count' messages have been (or two seconds) */
static void
we_said(unsigned count)
{
	unsigned counts[16];

	for (unsigned waited = 0; sent_count < count && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
}

/* a QRTR packet of ours that was sent: its header and where its bytes are */
static const uint8_t *
qrtr_said(unsigned n, struct qrtr_header *header, uint32_t *size)
{
	if (n >= sent_count || sent[n].length < sizeof(*header)) {
		return NULL;
	}
	memcpy(header, sent[n].data, sizeof(*header));
	*size = header->size;
	return sent[n].data + sizeof(*header);
}

/* a QRTR datagram of the DSP's, from its node's port `from_port' to our port `to', into our first intent */
static void
dsp_datagram(uint32_t from_port, uint32_t to, const void *bytes, uint32_t length)
{
	uint8_t packet[256] = { 0 };
	struct qrtr_header header = { 1, QRTR_DATA, 5, from_port, 0, length, QRTR_US, to };

	memcpy(packet, &header, sizeof(header));
	memcpy(packet + sizeof(header), bytes, length);
	dsp_sends(5, 1, packet, (uint32_t)sizeof(header) + ((length + 3) & ~3u));
}

/*
 * glink_ssr and FastRPC: the DSP opens them on every start. Not answered while adsp_chan is off (as before); answered
 * and opened when it is on, and what comes in on them is let go of -- not handed to the audio services' protocol, which
 * would take it for an APR packet.
 */
static void
extra_channels(void)
{
	unsigned counts[16];
	thread_t thread;
	uint8_t bytes[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	for (unsigned c = CHANNEL_SSR; c < CHANNELS; c++) {
		glink.channel[c].off = !fix.chan;
	}
	dsp_opens(6, "glink_ssr", 10);
	pump();
	dsp_reads(counts);
	CHECK(counts[GLINK_OPEN_ACK] == 0 && glink.channel[CHANNEL_SSR].theirs == 0, "off: glink_ssr is not answered");
	CHECK(logged("the DSP opens \"glink_ssr\" as its channel 6: left unanswered"), "and said so: %s", log_text);

	fix.chan = true;
	for (unsigned c = CHANNEL_SSR; c < CHANNELS; c++) {
		glink.channel[c].off = false;
	}
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	channel_opened(CHANNEL_SSR, 6);
	channel_opened(CHANNEL_FASTRPC, 7);
	dsp_reads(counts);
	CHECK(glink.channel[CHANNEL_SSR].open && glink.channel[CHANNEL_FASTRPC].open, "on: both are open");
	CHECK(glink.channel[CHANNEL_SSR].our_intent_count == 4 && glink.channel[CHANNEL_FASTRPC].our_intent_count == 21,
	    "their intents offered: %u and %u", glink.channel[CHANNEL_SSR].our_intent_count,
	    glink.channel[CHANNEL_FASTRPC].our_intent_count);
	dsp_sends(7, 1, bytes, sizeof(bytes));
	WAIT_FOR(logged("\"fastrpcglink-apps-dsp\": 12 bytes from the DSP, not answered: 010203040506070809"), 2000);
	CHECK(logged("\"fastrpcglink-apps-dsp\": 12 bytes from the DSP, not answered: 010203040506070809"), "logged in hex: %s",
	    log_text);
	CHECK(apr_in == 0, "not taken for an APR packet: %u", apr_in);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* the services of ours: told after the hello, told again to a lookup, a locator that answers, a file service that answers */
static void
our_services(void)
{
	struct qrtr_header header;
	const uint8_t *body;
	uint32_t size;
	thread_t thread;
	/* GET_DOMAIN_LIST_REQ for "tms/servreg": txn 7, message 0x21, TLV 1 the string of 11 bytes, no length byte of its own (top level) */
	const uint8_t get_domains[] = { 0, 7, 0, 0x21, 0, 14, 0, 0x01, 11, 0, 't', 'm', 's', '/', 's', 'e', 'r', 'v', 'r', 'e', 'g' };
	const uint8_t strange[] = { 0, 9, 0, 0x77, 0, 0, 0 };
	const uint8_t read[] = { 0, 1, '/', 'r', 'e', 'a', 'd', 'o', 'n', 'l', 'y', '/', 'x', 0, 'o', 'c', 't', 'e', 't', 0 };
	const uint8_t write[] = { 0, 2, '/', 'r', 'w', '/', 'c', 0, 'o', 'c', 't', 'e', 't', 0, 'b', 'l', 'k', 's', 'i', 'z', 'e', 0, '4', '0', '9', '6',
		                  0, 'w', 'i', 'n', 'd', 'o', 'w', 's', 'i', 'z', 'e', 0, '8', 0 };
	const uint8_t data[] = { 0, 3, 0, 1, 'x', 'y' };
	struct qrtr_control lookup = { .command = QRTR_NEW_LOOKUP, .words = { QRTR_SERVICE_LOCATOR, 0, 0, 0 } };
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} looking = { { 1, QRTR_NEW_LOOKUP, 5, 0x77, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { 0 } };

	fix.qmi = fix.tftp = true;
	services_link(&thread);
	dsp_hello(5);
	we_said(3);
	CHECK(sent_count == 3, "our hello, and two services: %u data messages", sent_count);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && header.type == QRTR_HELLO, "the hello first");
	for (unsigned n = 1; n < 3; n++) {
		struct qrtr_control control;

		body = qrtr_said(n, &header, &size);
		CHECK(body != NULL && header.type == QRTR_NEW_SERVER && header.to_port == QRTR_CONTROL && header.from_node == QRTR_US &&
		    size == sizeof(control), "message %u is a NEW_SERVER to the control port", n);
		if (body == NULL) {
			continue;
		}
		memcpy(&control, body, sizeof(control));
		CHECK(control.command == QRTR_NEW_SERVER && control.words[2] == QRTR_US, "message %u: our node", n);
		if (n == 1) {
			CHECK(control.words[0] == 0x40 && control.words[1] == (1u | 1u << 8) && control.words[3] == QRTR_PORT_LOCATOR,
			    "the locator: service %#x, version/instance %#x, port %#x", control.words[0], control.words[1], control.words[3]);
		} else {
			CHECK(control.words[0] == 4096 && control.words[1] == 1 && control.words[3] == QRTR_PORT_TFTP,
			    "the file service: service %u, %#x, port %#x", control.words[0], control.words[1], control.words[3]);
		}
	}

	/* a lookup for the locator: told to the port the DSP looked from */
	sent_count = 0;
	looking.control = lookup;
	dsp_sends(5, 1, &looking, sizeof(looking));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(sent_count == 1 && body != NULL && header.type == QRTR_NEW_SERVER && header.to_port == 0x77 && header.to_node == 5,
	    "a lookup is answered with the locator, to its port: %u messages", sent_count);

	/* the locator: the domains of a service, none; a message it does not know, malformed */
	sent_count = 0;
	dsp_datagram(0x33, QRTR_PORT_LOCATOR, get_domains, sizeof(get_domains));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && header.type == QRTR_DATA && header.from_port == QRTR_PORT_LOCATOR && header.to_port == 0x33 &&
	    header.to_node == 5, "the locator answers the client, from its port");
	CHECK(size == 7 + 17 && body[0] == 2 && body[1] == 7 && body[2] == 0 && body[3] == 0x21 && body[4] == 0 && body[5] == 17,
	    "a QMI response of the same transaction and message, 17 bytes of TLVs (type %u, %u bytes)", body ? body[0] : 99, size);
	CHECK(size >= 24 && body[7] == 2 && body[10] == 0 && body[11] == 0 && body[14] == 0x10 && body[17] == 0 && body[19] == 0x11 &&
	    body[22] == 1, "success, no domains, a database revision");
	CHECK(logged("ASKED for the domains of the service \"tms/servreg\": none"), "the name asked for is in the log: %s", log_text);
	sent_count = 0;
	dsp_datagram(0x33, QRTR_PORT_LOCATOR, strange, sizeof(strange));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && size == 14 && body[0] == 2 && body[1] == 9 && body[3] == 0x77 && body[7] == 2 && body[10] == 1 &&
	    body[12] == 1, "an unknown message is answered, as malformed (result 1, error 1)");

	/* the file service: a read is "not found"; a write gets an OACK with the block size cut to 1024, an unknown option left out */
	sent_count = 0;
	dsp_datagram(0x44, QRTR_PORT_TFTP, read, sizeof(read));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && header.from_port == QRTR_PORT_TFTP && header.to_port == 0x44 && size >= 4 && body[1] == 5 && body[3] == 1,
	    "a read is answered with the error \"file not found\"");
	sent_count = 0;
	dsp_datagram(0x44, QRTR_PORT_TFTP, write, sizeof(write));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && size == 2 + 8 + 5 && body[1] == 6 && memcmp(body + 2, "blksize\0" "1024\0", 13) == 0,
	    "a write is answered with an OACK of the block size cut (%u bytes)", size);
	sent_count = 0;
	dsp_datagram(0x44, QRTR_PORT_TFTP, data, sizeof(data));
	we_said(1);
	body = qrtr_said(0, &header, &size);
	CHECK(body != NULL && size == 4 && body[1] == 4 && body[3] == 1, "a block of data is acknowledged by its number");
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/* with none of adsp_qmi, adsp_tftp on, the hello is answered and nothing more is told, and nothing listens on the ports */
static void
no_services_by_default(void)
{
	thread_t thread;
	const uint8_t get_domains[] = { 0, 7, 0, 0x21, 0, 0, 0 };

	services_link(&thread);
	dsp_hello(5);
	we_said(1);
	usleep(100000);
	we_said(1);
	CHECK(sent_count == 1, "only our hello: %u data messages", sent_count);
	dsp_datagram(0x33, QRTR_PORT_LOCATOR, get_domains, sizeof(get_domains));
	usleep(100000);
	we_said(2);
	CHECK(sent_count == 1, "nothing answers on the locator's port: %u", sent_count);
	CHECK(logged("nobody here listens there"), "said so");
	link_stop();
}

/* adsp_smp2p=1: "sleepstate" and "rdbg" beside "master-kernel", all three valid; off: the one */
static void
smp2p_entries(void)
{
	struct smp2p ours;
	uint32_t at;

	phone();
	shared_memory();
	smem_item_made(ITEM_SMP2P_OURS, NULL, 344);     /* (made by a kernel before, as step 6 allows: making one takes the hardware lock) */
	glink_queues();
	fix.smp2p = true;
	CHECK(step_our_item(), "step 6 fills in our item: %s", log_text);
	at = our_item_find();
	CHECK(at != 0 && smem_peek(at, &ours, sizeof(ours)), "our item is there");
	CHECK(ours.valid == 3 && ours.total == 16, "three valid entries of sixteen: %u of %u", ours.valid, ours.total);
	CHECK(smp2p_entry(&ours, "master-kernel") == 0 && smp2p_entry(&ours, "sleepstate") == 1 && smp2p_entry(&ours, "rdbg") == 2,
	    "the three by name, the stop word first");
	CHECK(ours.entry[0].value == 0 && ours.entry[1].value == 1u << 12 && ours.entry[2].value == 0,
	    "the stop word and rdbg zero, sleepstate \"awake\" (bit 12, as Android's smp2p_sleepstate.c): %#x %#x %#x",
	    ours.entry[0].value, ours.entry[1].value, ours.entry[2].value);
}

static void
smp2p_one_entry(void)
{
	struct smp2p ours;

	phone();
	shared_memory();
	smem_item_made(ITEM_SMP2P_OURS, NULL, 344);
	glink_queues();
	CHECK(step_our_item(), "step 6 fills in our item: %s", log_text);
	CHECK(smem_peek(our_item_find(), &ours, sizeof(ours)) && ours.valid == 1 && smp2p_entry(&ours, "master-kernel") == 0 &&
	    smp2p_entry(&ours, "sleepstate") < 0, "one entry, the stop word, by default");
}


/* ---- FastRPC (adsp_fastrpc): the host's side of the DSP's remote calls, the DSP played by the test --------------- */

/* the link and the channel "fastrpcglink-apps-dsp" (the DSP's channel 7) open, the DSP's 24 intents on it, the thread of ours started */
static void
rpc_start(unsigned level, thread_t *link)
{
	struct {
		uint32_t pairs[48];
	} intents;

	for (unsigned i = 0; i < 24; i++) {
		intents.pairs[2 * i] = 0x800;
		intents.pairs[2 * i + 1] = 20 + i;
	}
	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	sent_count = 0;
	fastrpc_log = rpc_log_test;
	fix.chan = true;
	fix.fastrpc = level;
	fix.fastrpc_error = 2;
	test_rpc_stream = true;
	for (unsigned c = CHANNEL_SSR; c < CHANNELS; c++) {
		glink.channel[c].off = false;
	}
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, link) == KERN_SUCCESS, "the link's thread");
	channel_opened(CHANNEL_FASTRPC, 7);
	dsp_says(GLINK_INTENT, 7, 24, &intents, sizeof(intents));
	fastrpc_start();
}

/* the call number n we have sent, as the DSP finds it: false if there is not one yet */
static bool
rpc_call(unsigned n, struct rpc_message *message)
{
	we_said(n + 1);
	if (n >= sent_count || sent[n].length != 40) {
		return false;
	}
	memcpy(message, sent[n].data, sizeof(*message));
	return true;
}

/* the memory of a call, where the DSP has it */
static uint8_t *
rpc_memory_of(const struct rpc_message *message)
{
	if (message->page_address < TEST_DSP_ADDRESS || message->page_address >= TEST_DSP_ADDRESS + 16 * 4096) {
		return NULL;
	}
	return test_rpc_memory + (message->page_address - TEST_DSP_ADDRESS);
}

static unsigned rpc_intent;

/* the DSP's answer to a call: 16 bytes, the context back and a result */
static void
rpc_reply(uint64_t ctx, int32_t retval)
{
	struct rpc_response response = { ctx, retval, 0 };

	dsp_sends(7, 1 + rpc_intent++ % 5, &response, sizeof(response));
}

/* where argument i of a call is in the memory, as the DSP works it out: its page's address, and the pointer's low twelve bits */
static uint32_t
rpc_argument_at(const uint8_t *memory, unsigned count, unsigned i)
{
	uint64_t pv, page;

	memcpy(&pv, memory + 16 * i, 8);
	memcpy(&page, memory + 24 * count + 16 * i, 8);
	return (uint32_t)(page - TEST_DSP_ADDRESS) + (uint32_t)(pv & 0xfff);
}

/* the attach: one call, byte for byte what Android's adsprpc sends for FASTRPC_INIT_ATTACH_SENSORS; a stray answer is let go of; then done */
static void
fastrpc_attach(void)
{
	struct rpc_message message;
	thread_t link;
	const uint8_t *memory;
	uint64_t pv, page[2];
	int32_t list[2];
	uint32_t tgid, zeros = 0;

	rpc_start(1, &link);
	CHECK(rpc_call(0, &message), "the attach is sent: %u messages", sent_count);
	CHECK(sent[0].length == 40, "40 bytes: %u", sent[0].length);
	CHECK(message.pid == 0 && message.tid == 700 && (message.ctx & 3) == 2 && message.ctx >> 4 != 0 && message.handle == 1 &&
	    message.sc == 0x00010000, "pid %u tid %u ctx %#llx handle %u sc %#x", message.pid, message.tid, (unsigned long long)message.ctx,
	    message.handle, message.sc);
	CHECK(message.page_address == TEST_DSP_ADDRESS && message.page_size == 0x1000, "the memory: %#llx, %#llx",
	    (unsigned long long)message.page_address, (unsigned long long)message.page_size);
	memory = rpc_memory_of(&message);
	CHECK(memory != NULL, "the memory is in what the DSP can reach");
	if (memory != NULL) {
		memcpy(&pv, memory, 8);
		CHECK((pv & 0xfff) == 0x200 && *(const uint64_t *)(memory + 8) == 4, "the descriptor: pointer %#llx, length %llu",
		    (unsigned long long)pv, (unsigned long long)*(const uint64_t *)(memory + 8));
		memcpy(list, memory + 16, sizeof(list));
		CHECK(list[0] == 1 && list[1] == 0, "its piece: one, from page 0");
		memcpy(page, memory + 24, sizeof(page));
		CHECK(page[0] == TEST_DSP_ADDRESS && page[1] == 0x1000, "its page: %#llx, %#llx", (unsigned long long)page[0],
		    (unsigned long long)page[1]);
		memcpy(&tgid, memory + 0x200, 4);
		CHECK(tgid == 700 && rpc_argument_at(memory, 1, 0) == 0x200, "the process id 700 at 0x200: %u, found at %#x", tgid,
		    rpc_argument_at(memory, 1, 0));
		/* the file descriptors, the CRCs and everything else in the used part of the memory: zero (not what was there before) */
		for (unsigned at = 0x28; at < 0x1a8; at++) {
			zeros |= memory[at];
		}
		for (unsigned at = 0x1a8; at < 0x200; at++) {
			zeros |= memory[at];
		}
		for (unsigned at = 0x204; at < 0x280; at++) {
			zeros |= memory[at];
		}
		CHECK(zeros == 0, "the rest of the first descriptors zero");
	}
	rpc_reply(message.ctx ^ 0x10, 0);               /* (some other call's) */
	WAIT_FOR(logged("NOT THE ANSWER TO THE CALL WAITED FOR"), 2000);
	CHECK(logged("NOT THE ANSWER TO THE CALL WAITED FOR") && !logged("ATTACHED"), "a stray answer is not the attach's: %s", log_text);
	rpc_reply(message.ctx, 0);
	WAIT_FOR(!rpc.runs, 3000);
	CHECK(!rpc.runs, "the thread ended after the attach (level 1)");
	CHECK(logged("ATTACHED to the sensor domain"), "said so: %s", log_text);
	usleep(100000);
	we_said(2);
	CHECK(sent_count == 1, "level 1 sends nothing after the attach: %u messages", sent_count);
	CHECK(test_rpc_taken == 1 && test_rpc_given == 1 && !test_rpc_held, "the memory was taken and given back: %u, %u", test_rpc_taken,
	    test_rpc_given);
	CHECK(logged("> pid 0 tid 700 ctx ") && logged("< ctx "), "both ways in the log: %s", log_text);
	link_stop();
}

/* an error answer to the attach: asked again (the sensor domain may not be up), and then taken */
static void
fastrpc_attach_retried(void)
{
	struct rpc_message first, second;
	thread_t link;

	rpc.attach_retry_ms = 20;
	rpc_start(1, &link);
	CHECK(rpc_call(0, &first), "the attach is sent");
	rpc_reply(first.ctx, (int32_t)0x80000401);
	WAIT_FOR(sent_count >= 2 || (we_said(2), sent_count >= 2), 3000);
	CHECK(rpc_call(1, &second) && second.ctx != first.ctx && second.handle == 1 && second.sc == 0x00010000, "asked again, with another context");
	CHECK(logged("answered with the error 0x80000401: asked again"), "the error is in the log: %s", log_text);
	rpc_reply(second.ctx, 0);
	WAIT_FOR(!rpc.runs, 3000);
	CHECK(logged("ATTACHED") && !rpc.runs, "attached at the second try");
	link_stop();
}

/* the DSP does not answer the attach: said, the SMMU's refusals asked for, the thread ends and the memory is given back */
static void
fastrpc_attach_unanswered(void)
{
	thread_t link;

	rpc.attach_wait_ms = 150;
	rpc_start(3, &link);
	WAIT_FOR(!rpc.runs, 5000);
	CHECK(!rpc.runs, "the thread ended");
	CHECK(logged("THE ATTACH GOT NO ANSWER") && logged("NOT ATTACHED"), "said: %s", log_text);
	CHECK(test_rpc_faults == 1, "the SMMU's refusals asked for: %u", test_rpc_faults);
	we_said(2);
	CHECK(sent_count == 1, "nothing after the attach: %u", sent_count);
	/* (the call is still open as far as the DSP is concerned: it may yet write into the memory, so the memory stays until its shutdown) */
	CHECK(test_rpc_taken == 1 && test_rpc_given == 0 && test_rpc_held, "the memory is kept: %u, %u", test_rpc_taken, test_rpc_given);
	fastrpc_release(false);
	CHECK(test_rpc_given == 1 && !test_rpc_held, "and given back at the DSP's shutdown");
	link_stop();
}

/* no memory the DSP can reach (the SMMU says no): FastRPC does nothing, the link goes on */
static void
fastrpc_no_memory(void)
{
	thread_t link;

	test_rpc_refuse = true;
	rpc_start(3, &link);
	WAIT_FOR(!rpc.runs, 5000);
	CHECK(!rpc.runs && logged("NO MEMORY THE DSP CAN REACH"), "said, and ended: %s", log_text);
	we_said(1);
	usleep(50000);
	we_said(1);
	CHECK(sent_count == 0 && test_rpc_taken == 0 && test_rpc_given == 0, "nothing sent: %u", sent_count);
	CHECK(glink.channel[CHANNEL_FASTRPC].open && glink.up, "the link is as it was");
	link_stop();
}

/* off (adsp_fastrpc unset): nothing is started, nothing taken */
static void
fastrpc_off(void)
{
	thread_t link;

	rpc_start(0, &link);
	usleep(100000);
	we_said(1);
	CHECK(!rpc.runs && sent_count == 0 && test_rpc_taken == 0, "nothing: %u", sent_count);
	link_stop();
}

/* the whole: attach, the listener's two initialisers, the next2 that stays open, a request of the DSP's, its error answer on the next next2 */
static void
fastrpc_listener(void)
{
	struct rpc_message message;
	thread_t link;
	const uint8_t *memory;
	uint64_t pv, page[2];
	uint32_t first[4], at, request[4] = { 0x77, 5, 0x01020300, 29 };
	uint8_t *out;
	const char text[] = "apps_std\0/vendor/etc/sensors";

	rpc_start(3, &link);
	CHECK(rpc_call(0, &message), "the attach");
	rpc_reply(message.ctx, 0);
	/* init2 (method 3) first, as Android's listener; here it fails, so the old init (method 2) follows: handle 3, no arguments, the
	 * listener's thread, the process id */
	for (unsigned n = 1; n <= 2; n++) {
		CHECK(rpc_call(n, &message), "call %u sent", n);
		CHECK(message.handle == 3 && message.sc == (n == 1 ? 0x03000000u : 0x02000000u) && message.pid == 700 && message.tid == 701 &&
		    (message.ctx & 3) == 2, "init%s: handle %u sc %#x pid %u tid %u", n == 1 ? "2" : "", message.handle, message.sc, message.pid,
		    message.tid);
		CHECK(message.page_size == 0x1000 && rpc_memory_of(&message) != NULL, "its memory: just the descriptors' tail");
		rpc_reply(message.ctx, n == 1 ? (int32_t)0x80000414 : 0);
	}
	CHECK(logged("the old init is tried"), "init2's failure said: %s", log_text);
	/* next2: 2 in, 2 out; stays open */
	CHECK(rpc_call(3, &message), "next2 is sent");
	CHECK(message.handle == 3 && message.sc == 0x04020200 && message.pid == 700 && message.tid == 701, "next2: handle %u sc %#x pid %u tid %u",
	    message.handle, message.sc, message.pid, message.tid);
	memory = rpc_memory_of(&message);
	CHECK(memory != NULL && message.page_size == 0x2000, "the memory has the 4096 bytes of room: %#llx", (unsigned long long)message.page_size);
	if (memory == NULL) {
		link_stop();
		return;
	}
	/* in: {previous ctx, previous result, previous length, our room}; the second in argument empty; out: 16 bytes and 4096 */
	at = rpc_argument_at(memory, 4, 0);
	memcpy(first, memory + at, sizeof(first));
	CHECK(first[0] == 0 && first[1] == 0xffffffffu && first[2] == 0 && first[3] == 4096, "the first call's arguments: %#x %#x %u %u", first[0],
	    first[1], first[2], first[3]);
	memcpy(&pv, memory + 16, 8);
	CHECK(pv == 0 && *(const uint64_t *)(memory + 24) == 0, "the second in argument is empty");
	CHECK(*(const uint64_t *)(memory + 16 * 2 + 8) == 16 && *(const uint64_t *)(memory + 16 * 3 + 8) == 4096, "the out arguments' lengths");
	memcpy(page, memory + 24 * 4 + 16 * 3, sizeof(page));
	CHECK(page[1] == 0x2000 || page[1] == 0x1000, "the 4096-byte argument's page: %#llx", (unsigned long long)page[1]);
	CHECK(rpc.outstanding && rpc.runs, "the call stays open");
	usleep(100000);
	we_said(5);
	CHECK(sent_count == 4, "nothing more sent while it is open: %u", sent_count);
	/* the DSP has a request: its three words and the arguments' length in the first out argument, the bytes in the second */
	out = test_rpc_memory + rpc_argument_at(memory, 4, 2);
	memcpy(out, request, sizeof(request));
	memcpy(test_rpc_memory + rpc_argument_at(memory, 4, 3), text, sizeof(text));
	rpc_reply(message.ctx, 0);
	WAIT_FOR(logged("REQUEST 1 OF THE DSP'S"), 2000);
	CHECK(logged("REQUEST 1 OF THE DSP'S: ctx 0x77 handle 5 sc 0x1020300 (method 1, 2 in, 3 out, handles 0/0), 29 bytes of arguments: \"apps_std./vendor/etc/sensors.\""),
	    "the request is in the log, with its text: %s", log_text);
	/* ... and the next next2 carries our answer: its context and an error result */
	CHECK(rpc_call(4, &message), "the next next2");
	memory = rpc_memory_of(&message);
	CHECK(memory != NULL && message.sc == 0x04020200, "again next2");
	if (memory != NULL) {
		memcpy(first, memory + rpc_argument_at(memory, 4, 0), sizeof(first));
		CHECK(first[0] == 0x77 && first[1] == 2 && first[2] == 0 && first[3] == 4096, "it says: ctx %#x result %u length %u room %u", first[0],
		    first[1], first[2], first[3]);
	}
	/* stopped while it is open: the thread ends, and the memory stays until the DSP is shut down */
	fastrpc_stop();
	CHECK(!rpc.runs, "stopped");
	CHECK(test_rpc_held && test_rpc_given == 0 && rpc.holds, "the memory is not given back with a call open");
	fastrpc_release(false);
	CHECK(!test_rpc_held && test_rpc_given == 1, "at the DSP's shutdown it is: %u", test_rpc_given);
	link_stop();
}

/* level 2 with init2 answered: the old init is not sent (Android's listener does not start it beside next2), and nothing follows */
static void
fastrpc_listener_init2(void)
{
	struct rpc_message message;
	thread_t link;

	rpc_start(2, &link);
	CHECK(rpc_call(0, &message), "the attach");
	rpc_reply(message.ctx, 0);
	CHECK(rpc_call(1, &message) && message.handle == 3 && message.sc == 0x03000000u && message.pid == 700 && message.tid == 701,
	    "init2 first: handle %u sc %#x", message.handle, message.sc);
	rpc_reply(message.ctx, 0);
	WAIT_FOR(!rpc.runs, 3000);
	CHECK(!rpc.runs, "the thread ended (level 2)");
	usleep(100000);
	we_said(3);
	CHECK(sent_count == 2, "no init after a good init2, no next2 at level 2: %u messages", sent_count);
	CHECK(test_rpc_given == 1 && !test_rpc_held, "the memory given back");
	link_stop();
}

/* ---- FastRPC at level 4: the default listener registered, and the DSP's files served (read only, from a tree of the host's) ---- */

/* a tree standing for the image's /hakios/dsp: made in a directory of the host's, which is the root of the fake file system */
static char vfs_dir[256];

static void
vfs_put(const char *path, const void *data, size_t length)
{
	char host[512], *slash;
	FILE *file;

	snprintf(host, sizeof(host), "%s%s", vfs_dir, path);
	for (slash = host + strlen(vfs_dir) + 1; (slash = strchr(slash, '/')) != NULL; slash++) {
		*slash = 0;
		mkdir(host, 0755);
		*slash = '/';
	}
	file = fopen(host, "wb");
	CHECK(file != NULL, "%s", host);
	if (file != NULL) {
		fwrite(data, 1, length, file);
		fclose(file);
	}
}

static uint8_t sample[5000];

static void
vfs_make(void)
{
	snprintf(vfs_dir, sizeof(vfs_dir), "%s/adsp-vfs-XXXXXX", getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp");
	CHECK(mkdtemp(vfs_dir) != NULL, "a directory");
	for (unsigned i = 0; i < sizeof(sample); i++) {
		sample[i] = (uint8_t)(i * 7 + 3);
	}
	vfs_put("/hakios/dsp/vendor/etc/sensors/sns_reg_config", sample, 5000);
	vfs_put("/hakios/dsp/vendor/etc/sensors/config/a.json", "{\"a\":1}\n", 8);
	vfs_put("/hakios/dsp/vendor/etc/sensors/config/b.json", "{}", 2);
	vfs_put("/hakios/dsp/persist/sensors/registry/registry/x", "registry", 8);
	vfs_put("/hakios/dsp/sys/devices/soc0/hw_platform", "MTP\n", 4);
	vfs_put("/hakios/other/secret", "no", 2);
	fake_vfs_root = vfs_dir;
}

static void
vfs_remove(void)
{
	char command[300];

	fake_vfs_root = NULL;
	if (strncmp(vfs_dir, "/", 1) == 0 && strstr(vfs_dir, "adsp-vfs-") != NULL) {
		snprintf(command, sizeof(command), "rm -rf '%s'", vfs_dir);
		if (system(command) != 0) {
			fprintf(stderr, "(the test's directory was not removed)\n");
		}
	}
}

/* input buffers as the DSP packs them {length, to 8, bytes}; the number of bytes */
static uint32_t
frs_pack_in(uint8_t *to, unsigned count, const void *const *data, const uint32_t *length)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < count; i++) {
		memcpy(to + at, &length[i], 4);
		at += 4;
		if (length[i] != 0) {
			at = (at + 7) & ~7u;
			memcpy(to + at, data[i], length[i]);
			at += length[i];
		}
	}
	return at;
}

static unsigned serve_n;                /* the number of the next2 that is open */
static int32_t serve_result;            /* what our next next2 said of the last request */
static uint32_t serve_ctx_back, serve_length;
static uint8_t serve_answer[70000];     /* the packed answer, copied out of the next next2 */
static struct rpc_message serve_message;
static uint32_t serve_ctx = 0x100;

/* the DSP asks `sc' of `handle' with the input buffers `packed' (the bytes of them: `length' as it says); our answer is on the next next2 */
static bool
serve_ask_raw(uint32_t handle, uint32_t sc, const uint8_t *packed, uint32_t length, uint32_t claimed)
{
	struct rpc_message next;
	uint32_t request[4] = { ++serve_ctx, handle, sc, claimed }, first[4];
	const uint8_t *memory;
	uint64_t in1_length;

	if (!rpc_call(serve_n, &serve_message) || (memory = rpc_memory_of(&serve_message)) == NULL) {
		return false;
	}
	memcpy(test_rpc_memory + rpc_argument_at(memory, 4, 2), request, sizeof(request));
	memcpy(test_rpc_memory + rpc_argument_at(memory, 4, 3), packed, length);
	{
		/* (each message of ours takes one of the DSP's intents: another is given for the next) */
		static uint32_t intent_id = 1000;
		uint32_t pair[2] = { 0x800, intent_id++ };

		dsp_says(GLINK_INTENT, 7, 1, pair, sizeof(pair));
	}
	rpc_reply(serve_message.ctx, 0);
	serve_n++;
	if (!rpc_call(serve_n, &next) || (memory = rpc_memory_of(&next)) == NULL) {
		return false;
	}
	memcpy(first, memory + rpc_argument_at(memory, 4, 0), sizeof(first));
	serve_ctx_back = first[0];
	serve_result = (int32_t)first[1];
	serve_length = first[2];
	memcpy(&in1_length, memory + 16 + 8, 8);
	CHECK(first[0] == request[0] && in1_length == first[2] && first[3] == 4096, "the next next2 carries: ctx %#x (%#x) result %d length %u (%llu) room %u",
	    first[0], request[0], (int32_t)first[1], first[2], (unsigned long long)in1_length, first[3]);
	if (serve_length != 0 && serve_length <= sizeof(serve_answer)) {
		memcpy(serve_answer, memory + rpc_argument_at(memory, 4, 1), serve_length);
	}
	return true;
}

static bool
serve_ask(uint32_t handle, uint32_t sc, unsigned count, const void *const *data, const uint32_t *length)
{
	uint8_t packed[4096];
	uint32_t n = frs_pack_in(packed, count, data, length);

	CHECK(n <= 4096, "the request fits");
	return serve_ask_raw(handle, sc, packed, n, n);
}

/* output buffer i of the answer {length, to 8, bytes}: where, and how long */
static const uint8_t *
serve_out(unsigned i, uint32_t *length)
{
	uint32_t at = 0, n = 0;

	for (unsigned k = 0; k <= i; k++) {
		if (at + 4 > serve_length) {
			*length = 0;
			return NULL;
		}
		memcpy(&n, serve_answer + at, 4);
		at += 4;
		if (n != 0) {
			at = (at + 7) & ~7u;
		}
		if (k == i) {
			break;
		}
		at += n;
	}
	*length = n;
	return serve_answer + at;
}

/* the whole sequence up to the first next2: attach, the default listener (opened as handle 9), its register, init2; `open_result' is the open's */
static bool
serve_start(thread_t *link, int32_t open_result)
{
	struct rpc_message message;
	const uint8_t *memory;
	uint32_t handle_out[2] = { 9, 0 };

	vfs_make();
	rpc_start(4, link);
	if (!rpc_call(0, &message)) {
		return false;
	}
	rpc_reply(message.ctx, 0);
	/* remotectl open: handle 0, SCALARS(0,2,2), pid 700 tid 700, the arguments: {22, 256}, the name; out: 8 and 256 bytes */
	if (!rpc_call(1, &message)) {
		return false;
	}
	CHECK(message.handle == 0 && message.sc == 0x00020200 && message.pid == 700 && message.tid == 700 && (message.ctx & 3) == 2,
	    "the open: handle %u sc %#x pid %u tid %u", message.handle, message.sc, message.pid, message.tid);
	memory = rpc_memory_of(&message);
	CHECK(memory != NULL, "its memory");
	if (memory == NULL) {
		return false;
	}
	{
		uint32_t words[2];

		memcpy(words, memory + rpc_argument_at(memory, 4, 0), sizeof(words));
		CHECK(words[0] == 22 && words[1] == 256, "its words: %u %u", words[0], words[1]);
		CHECK(memcmp(memory + rpc_argument_at(memory, 4, 1), "adsp_default_listener", 22) == 0, "its name");
		CHECK(*(const uint64_t *)(memory + 16 * 0 + 8) == 8 && *(const uint64_t *)(memory + 16 * 1 + 8) == 22 &&
		    *(const uint64_t *)(memory + 16 * 2 + 8) == 8 && *(const uint64_t *)(memory + 16 * 3 + 8) == 256, "the lengths of the four arguments");
	}
	if (open_result == 0) {
		memcpy(test_rpc_memory + rpc_argument_at(memory, 4, 2), handle_out, sizeof(handle_out));
	}
	rpc_reply(message.ctx, open_result);
	if (open_result == 0) {
		/* method 0 of the handle it gave: no arguments */
		if (!rpc_call(2, &message)) {
			return false;
		}
		CHECK(message.handle == 9 && message.sc == 0 && message.pid == 700 && message.tid == 700 && (message.ctx & 3) == 2,
		    "the register: handle %u sc %#x pid %u tid %u", message.handle, message.sc, message.pid, message.tid);
		rpc_reply(message.ctx, 0);
	}
	return true;
}

/* then init2 (3), next2 (4) */
static bool
serve_listener(unsigned first)
{
	struct rpc_message message;

	if (!rpc_call(first, &message)) {
		return false;
	}
	CHECK(message.handle == 3 && message.sc == 0x03000000u && message.tid == 701, "init2: handle %u sc %#x tid %u", message.handle, message.sc,
	    message.tid);
	rpc_reply(message.ctx, 0);
	if (!rpc_call(first + 1, &message)) {
		return false;
	}
	CHECK(message.handle == 3 && message.sc == 0x04020200, "next2: handle %u sc %#x", message.handle, message.sc);
	serve_n = first + 1;
	return true;
}

static void
serve_end(thread_t link)
{
	fastrpc_stop();
	CHECK(!rpc.runs, "stopped");
	fastrpc_release(false);
	CHECK(fake_vfs_vnodes == 0, "every vnode given back: %d", fake_vfs_vnodes);
	for (unsigned i = 0; i < DSP_FILES; i++) {
		CHECK(!frs.file[i].used, "file %u closed", i);
	}
	vfs_remove();
	link_stop();
}

/* a string request: the words, the name */
static bool
ask_name(uint32_t handle, uint32_t sc, uint32_t word0, uint32_t word1, const char *name)
{
	uint32_t words[2] = { word0, word1 }, lengths[2] = { 8, (uint32_t)strlen(name) + 1 };
	const void *data[2] = { words, name };

	return serve_ask(handle, sc, 2, data, lengths);
}

static uint32_t
out_word(unsigned buffer, uint32_t at)
{
	uint32_t length, word = 0;
	const uint8_t *data = serve_out(buffer, &length);

	if (data != NULL && at + 4 <= length) {
		memcpy(&word, data + at, 4);
	}
	return word;
}

/* the sequence of the register: byte for byte, then init2 and the next2 as before */
static void
fastrpc_serve_register(void)
{
	thread_t link;

	CHECK(serve_start(&link, 0), "the sequence");
	WAIT_FOR(logged("the default listener (handle 9) registered: result 0"), 2000);
	CHECK(logged("remotectl open \"adsp_default_listener\": result 0 (0), handle 9, nErr 0, dlerror \"\""), "the open said: %s", log_text);
	CHECK(logged("the default listener (handle 9) registered: result 0"), "the register said: %s", log_text);
	CHECK(serve_listener(3), "init2 and next2 follow the register");
	CHECK(logged("the listener's next2 begins: it stays open until the DSP has a request (and is served)"), "serving said");
	serve_end(link);
}

/* the DSP's refusal of the open: said, and the next steps go on (init2 is the next call) */
static void
fastrpc_serve_register_refused(void)
{
	thread_t link;

	CHECK(serve_start(&link, (int32_t)0x80000406), "the open is answered");
	CHECK(serve_listener(2), "init2 follows at once, there is no register");
	CHECK(logged("THE DEFAULT LISTENER IS NOT OPENED") && !logged("registered"), "said: %s", log_text);
	serve_end(link);
}

/* level 3 is as it was: the same register is not sent, the requests are not served */
static void
fastrpc_serve_level3_unchanged(void)
{
	struct rpc_message message;
	thread_t link;

	vfs_make();
	rpc_start(3, &link);
	CHECK(rpc_call(0, &message), "the attach");
	rpc_reply(message.ctx, 0);
	CHECK(rpc_call(1, &message) && message.handle == 3 && message.sc == 0x03000000u, "init2 comes straight after the attach at level 3");
	rpc_reply(message.ctx, 0);
	CHECK(rpc_call(2, &message) && message.sc == 0x04020200, "next2");
	serve_n = 2;
	CHECK(ask_name(0, 0x00020200, 9, 256, "apps_std"), "a request");
	CHECK(serve_result == (int32_t)fix.fastrpc_error && serve_length == 0, "answered with the error, nothing served: %d, %u", serve_result, serve_length);
	serve_end(link);
}

/*
 * adsp_fastrpc_log off (the default): the calls, the answers and the served requests are not said, and nor is the apps_std open;
 * a repeated error is said DSP_REPEAT_SAYS times, then only counted
 */
static void
fastrpc_log_off(void)
{
	thread_t link;
	uint32_t words[2] = { 0, 0 }, lengths[5] = { 8, 1, 2, 0, 3 };
	const char *name = "/vendor/etc/sensors/new.txt";
	const void *data5[5] = { words, "", ":", name, "w+" };
	unsigned refused = 0;

	rpc_log_test = false;
	CHECK(serve_start(&link, 0) && serve_listener(3), "the sequence");
	CHECK(ask_name(0, 0x00020200, 9, 256, "apps_std") && serve_result == 0 && out_word(0, 0) == 1, "apps_std is handle 1");
	CHECK(!logged("remotectl opens \"apps_std\"") && !logged("> pid ") && !logged("< ctx "), "the served calls are not said: %s", log_text);
	lengths[3] = (uint32_t)strlen(name) + 1;
	for (unsigned i = 0; i < 8; i++) {
		CHECK(serve_ask(1, 0x13050100, 5, data5, lengths) && serve_result == 20, "write %u refused: %d", i, serve_result);
	}
	for (const char *p = log_text; (p = strstr(p, "WRITE REFUSED")) != NULL; p++) {
		refused++;
	}
	CHECK(refused == DSP_REPEAT_SAYS && dsp_counted == 8 - DSP_REPEAT_SAYS, "a repeated refusal: said %u times, counted %u", refused, dsp_counted);
	CHECK(logged("further lines of this kind are only counted"), "the note at the last line said: %s", log_text);
	serve_end(link);
}

/*
 * The lines that name a file: a repeat of the name said last at that place is only counted, a different name is said, so the
 * first names of a probe are not used up by the one that repeats
 */
static void
fastrpc_log_names(void)
{
	thread_t link;
	const char *a = "/vendor/etc/sensors/a.json", *b = "/vendor/etc/sensors/b.json";
	const char *needle = "stat \"/vendor/etc/sensors/a.json\": not here";
	const char *p;
	unsigned said = 0;

	CHECK(serve_start(&link, 0) && serve_listener(3), "the sequence");
	CHECK(ask_name(0, 0x00020200, 9, 256, "apps_std") && serve_result == 0 && out_word(0, 0) == 1, "apps_std is handle 1");
	CHECK(ask_name(1, 0x1f020100, 31, (uint32_t)strlen(a) + 1, a) && serve_result == 2, "stat a");
	CHECK(ask_name(1, 0x1f020100, 31, (uint32_t)strlen(a) + 1, a) && serve_result == 2, "stat a again");
	CHECK(ask_name(1, 0x1f020100, 31, (uint32_t)strlen(b) + 1, b) && serve_result == 2, "stat b");
	CHECK(ask_name(1, 0x1f020100, 31, (uint32_t)strlen(a) + 1, a) && serve_result == 2, "stat a after b");
	for (p = log_text; (p = strstr(p, needle)) != NULL; p++) {
		said++;
	}
	CHECK(said == 2, "a said twice (first, and after b), a repeat only counted: said %u", said);
	CHECK(logged("stat \"/vendor/etc/sensors/b.json\": not here"), "b is said: %s", log_text);
	serve_end(link);
}

static void
fastrpc_serve_files(void)
{
	thread_t link;
	uint32_t length;
	const uint8_t *data;

	CHECK(serve_start(&link, 0) && serve_listener(3), "the sequence");
	/* remotectl opens apps_std: {handle, nErr}, the error (none) */
	CHECK(ask_name(0, 0x00020200, 9, 256, "apps_std"), "open apps_std");
	CHECK(serve_result == 0 && out_word(0, 0) == 1 && out_word(0, 4) == 0, "apps_std is handle 1: %d, %u, %u", serve_result, out_word(0, 0), out_word(0, 4));
	data = serve_out(1, &length);
	CHECK(data != NULL && length == 256, "the error text's room: %u", length);
	/* another interface: refused, with a text */
	CHECK(ask_name(0, 0x00020200, 9, 256, "apps_mem"), "open apps_mem");
	CHECK(serve_result == 0 && out_word(0, 0) == 0 && out_word(0, 4) == 1 && logged("remotectl opens \"apps_mem\": we have no such interface"),
	    "refused: %d, %u, %u", serve_result, out_word(0, 0), out_word(0, 4));
	/* stat (an extended method: 31, its number the first word): a file, a directory, a missing file */
	{
		struct {
			const char *path;
			int32_t result;
			uint32_t mode, size;
		} cases[] = {
			{ "/vendor/etc/sensors/sns_reg_config", 0, 0100444, 5000 },
			{ "/vendor/etc/sensors", 0, 040555, 0 },
			{ "/mnt/vendor/persist/sensors/registry/registry/x", 0, 0100444, 8 },
			{ "/persist/sensors/registry/registry/x", 0, 0100444, 8 },
			{ "/sys/devices/soc0/hw_platform", 0, 0100444, 4 },
			{ "/vendor/etc/sensors/missing.json", 2, 0, 0 },
			{ "/data/local/tmp/x", 2, 0, 0 },
			{ "/vendor/../other/secret", 2, 0, 0 },
			{ "/vendor/etc/sensors/../../../other/secret", 2, 0, 0 },
			{ "/vendorx/etc", 2, 0, 0 },
			{ "vendor/etc/sensors/sns_reg_config", 2, 0, 0 },
			{ "/hakios/other/secret", 2, 0, 0 },
		};

		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			CHECK(ask_name(1, 0x1f020100, 31, (uint32_t)strlen(cases[i].path) + 1, cases[i].path), "stat %s", cases[i].path);
			CHECK(serve_result == cases[i].result, "stat \"%s\": %d", cases[i].path, serve_result);
			if (cases[i].result == 0) {
				uint32_t size_low = out_word(0, 40);

				CHECK(out_word(0, 24) == cases[i].mode && size_low == cases[i].size && out_word(0, 44) == 0, "stat \"%s\": mode %o size %u", cases[i].path,
				    out_word(0, 24), size_low);
				serve_out(0, &length);
				CHECK(length == 96, "96 bytes of stat: %u", length);
			}
		}
		CHECK(logged("serve: stat \"/vendor/etc/sensors/missing.json\": not here"), "the path of a miss is in the log");
	}
	/* fopen_with_env (19): {...}, the variable, the delimiter, the name, the mode -> fd; then fread, fseek, ftell, fclose */
	{
		uint32_t words[2] = { 0, 0 }, lengths[5] = { 8, 5, 2, 0, 3 };
		const char *name = "/vendor/etc/sensors/sns_reg_config";
		const void *data5[5] = { words, "ENV", ":", name, "rb" };
		uint32_t fd, size, eof;

		lengths[3] = (uint32_t)strlen(name) + 1;
		lengths[1] = 4;
		CHECK(serve_ask(1, 0x13050100, 5, data5, lengths), "fopen_with_env");
		fd = out_word(0, 0);
		CHECK(serve_result == 0 && fd == 1, "fd %u, result %d", fd, serve_result);
		CHECK(fake_vfs_vnodes == 0, "an open file holds no vnode between calls: %d", fake_vfs_vnodes);
		/* fread {fd, 100} */
		{
			uint32_t in[2] = { fd, 100 }, one = 8;
			const void *d[1] = { in };

			CHECK(serve_ask(1, 0x04010200, 1, d, &one), "fread");
			size = out_word(0, 0);
			eof = out_word(0, 4);
			data = serve_out(1, &length);
			CHECK(serve_result == 0 && size == 100 && eof == 0 && length == 100 && memcmp(data, sample, 100) == 0, "100 bytes: %d %u %u %u", serve_result, size, eof, length);
		}
		/* ftell, fseek (to 4900 from the start), fread 200: 100 bytes and the end */
		{
			uint32_t in[3] = { fd, 0, 0 }, one = 4, three = 12;
			const void *d[1] = { in };

			CHECK(serve_ask(1, 0x08010100, 1, d, &one), "ftell");
			CHECK(serve_result == 0 && out_word(0, 0) == 100, "ftell: %u", out_word(0, 0));
			in[1] = 4900;
			CHECK(serve_ask(1, 0x09010000, 1, d, &three), "fseek");
			CHECK(serve_result == 0, "fseek: %d", serve_result);
			in[1] = 200;
			one = 8;
			CHECK(serve_ask(1, 0x04010200, 1, d, &one), "fread to the end");
			data = serve_out(1, &length);
			CHECK(serve_result == 0 && out_word(0, 0) == 100 && out_word(0, 4) == 1 && length == 200 && memcmp(data, sample + 4900, 100) == 0,
			    "the last 100: %d %u %u %u", serve_result, out_word(0, 0), out_word(0, 4), length);
			/* fseek from the end (-10) and a seek before the start */
			in[1] = (uint32_t)-10;
			in[2] = 2;
			CHECK(serve_ask(1, 0x09010000, 1, d, &three) && serve_result == 0, "fseek -10 from the end");
			one = 4;
			CHECK(serve_ask(1, 0x08010100, 1, d, &one) && out_word(0, 0) == 4990, "ftell 4990: %u", out_word(0, 0));
			in[1] = (uint32_t)-6000;
			in[2] = 1;
			CHECK(serve_ask(1, 0x09010000, 1, d, &three) && serve_result == 14, "a seek before the start is refused: %d", serve_result);
		}
		/* too much at once, a descriptor we have not given: refused, and nothing is read past our buffers */
		{
			uint32_t in[2] = { fd, 1u << 20 }, one = 8;
			const void *d[1] = { in };

			CHECK(serve_ask(1, 0x04010200, 1, d, &one) && serve_result == 14 && serve_length == 0, "a megabyte at once: %d %u", serve_result, serve_length);
			in[1] = 0x7fffffff;
			CHECK(serve_ask(1, 0x04010200, 1, d, &one) && serve_result == 14, "2 GB at once: %d", serve_result);
			in[0] = 77;
			in[1] = 4;
			CHECK(serve_ask(1, 0x04010200, 1, d, &one) && serve_result == 14, "a file that is not open: %d", serve_result);
			in[0] = fd;
			CHECK(serve_ask(1, 0x03010000, 1, d, &one) && serve_result == 0, "fclose");
			CHECK(serve_ask(1, 0x03010000, 1, d, &one) && serve_result == 14, "fclose again: %d", serve_result);
			CHECK(fake_vfs_vnodes == 0, "no vnode held after the reads: %d", fake_vfs_vnodes);
			CHECK(serve_ask(1, 0x02000000, 0, NULL, NULL) && serve_result == 0, "fflush");
		}
	}
	/* a write: refused, in the log with its path; nothing is created */
	{
		uint32_t words[2] = { 0, 0 }, lengths[5] = { 8, 1, 2, 0, 3 };
		const char *name = "/vendor/etc/sensors/new.txt";
		const void *data5[5] = { words, "", ":", name, "w+" };
		struct stat st;
		char host[400];

		lengths[3] = (uint32_t)strlen(name) + 1;
		CHECK(serve_ask(1, 0x13050100, 5, data5, lengths), "fopen for writing");
		CHECK(serve_result == 20 && logged("fopen \"/vendor/etc/sensors/new.txt\" mode \"w+\": WRITE REFUSED"), "refused: %d: %s", serve_result, log_text);
		data5[4] = "a";
		lengths[4] = 2;
		CHECK(serve_ask(1, 0x13050100, 5, data5, lengths) && serve_result == 20, "append refused");
		snprintf(host, sizeof(host), "%s/hakios/dsp/vendor/etc/sensors/new.txt", vfs_dir);
		CHECK(stat(host, &st) != 0, "nothing was created");
		/* mkdir (29), fremove (24), rmdir (30), frename (33: extended, its number first), ftrunc (32): refused, whatever their arguments */
		CHECK(ask_name(1, 0x1d020000, 4, 12, "/vendor/etc/d") && serve_result == 20, "mkdir refused: %d", serve_result);
		CHECK(ask_name(1, 0x18020000, 34, 0, "/vendor/etc/sensors/config/a.json") && serve_result == 20, "fremove refused: %d", serve_result);
		CHECK(logged("apps_std method 24 on \"/vendor/etc/sensors/config/a.json\": WRITE REFUSED"), "fremove's path is in the log");
		CHECK(ask_name(1, 0x1e020000, 34, 0, "/vendor/etc/sensors/config") && serve_result == 20, "rmdir refused: %d", serve_result);
		{
			const char *from = "/vendor/etc/sensors/config/a.json", *to = "/vendor/etc/sensors/config/c.json";
			uint32_t w[3] = { 33, (uint32_t)strlen(from) + 1, (uint32_t)strlen(to) + 1 }, l[3] = { 12, w[1], w[2] };
			const void *d[3] = { w, from, to };

			CHECK(serve_ask(1, 0x1f030000, 3, d, l) && serve_result == 20, "frename refused: %d", serve_result);
			CHECK(logged("apps_std method 33 on \"/vendor/etc/sensors/config/a.json\": WRITE REFUSED"), "frename's path is in the log");
		}
		{
			uint32_t w[3] = { 32, 1, 0 }, l = 12;
			const void *d[1] = { w };

			CHECK(serve_ask(1, 0x1f010000, 1, d, &l) && serve_result == 20, "ftrunc refused: %d", serve_result);
		}
		CHECK(logged("apps_std method 29 on \"/vendor/etc/d\": WRITE REFUSED"), "its path is in the log");
		snprintf(host, sizeof(host), "%s/hakios/dsp/vendor/etc/sensors/config/a.json", vfs_dir);
		CHECK(stat(host, &st) == 0, "the file is still there");
		CHECK(!logged("fopen \"/vendor/etc/sensors/new.txt\": fd"), "never opened");
	}
	/* fileExists (22): one byte out, 1 for a file or a directory of ours, 0 for anything else; fsync (23): nothing to do */
	{
		struct {
			const char *path;
			uint8_t exists;
		} cases[] = {
			{ "/vendor/etc/sensors/sns_reg_config", 1 }, { "/mnt/vendor/persist/sensors/registry", 1 }, { "/vendor/etc/nothing", 0 },
			{ "/hakios/other/secret", 0 }, { "/vendor/../other/secret", 0 },
		};

		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			const uint8_t *b;

			CHECK(ask_name(1, 0x16020100, (uint32_t)strlen(cases[i].path) + 1, 0, cases[i].path), "fileExists %s", cases[i].path);
			b = serve_out(0, &length);
			CHECK(serve_result == 0 && b != NULL && length == 1 && b[0] == cases[i].exists, "fileExists \"%s\": %d, %u bytes, %u",
			    cases[i].path, serve_result, length, b != NULL ? b[0] : 99);
		}
		{
			uint32_t w = 1, l = 4;
			const void *d[1] = { &w };

			CHECK(serve_ask(1, 0x17010000, 1, d, &l) && serve_result == 0, "fsync: %d", serve_result);
		}
	}
	/* opendir (26), readdir (28) until eof, closedir (27) */
	{
		uint64_t dir, in64;
		uint32_t one64 = 8;
		const void *d[1] = { &in64 };
		char names[4][64];
		unsigned n = 0;

		CHECK(ask_name(1, 0x1a020100, 26, 0, "/vendor/etc/sensors/config"), "opendir");
		if (serve_result != 0) {
			CHECK(false, "opendir answered %d", serve_result);
			serve_end(link);
			return;
		}
		memcpy(&dir, serve_out(0, &length), 8);
		CHECK(dir == 1 || dir == 2, "a dir handle: %llu", (unsigned long long)dir);
		in64 = dir;
		for (unsigned i = 0; i < 6; i++) {
			CHECK(serve_ask(1, 0x1c010100, 1, d, &one64), "readdir");
			CHECK(serve_result == 0, "readdir: %d", serve_result);
			if (out_word(0, 260) != 0) {
				break;
			}
			data = serve_out(0, &length);
			CHECK(length == 264, "264 bytes of dirent: %u", length);
			if (n < 4) {
				snprintf(names[n], sizeof(names[n]), "%s", (const char *)data + 4);
			}
			n++;
		}
		CHECK(n == 2 && strcmp(names[0], "a.json") == 0 && strcmp(names[1], "b.json") == 0, "two names: %u, %s, %s", n, names[0], names[1]);
		CHECK(serve_ask(1, 0x1b010000, 1, d, &one64) && serve_result == 0, "closedir");
		CHECK(serve_ask(1, 0x1b010000, 1, d, &one64) && serve_result == 14, "closedir again: %d", serve_result);
		/* a file is not a directory, a missing directory is not there */
		CHECK(ask_name(1, 0x1a020100, 26, 0, "/vendor/etc/sensors/sns_reg_config") && serve_result == 2, "opendir of a file: %d", serve_result);
		CHECK(ask_name(1, 0x1a020100, 26, 0, "/vendor/etc/nothing") && serve_result == 2, "opendir of nothing: %d", serve_result);
	}
	serve_end(link);
}

/* a DSP that sends what is not valid: refused in every case, the thread goes on, no read past a buffer (the sanitizers watch) */
static void
fastrpc_serve_malformed(void)
{
	thread_t link;
	uint8_t packed[4096] = { 0 };
	uint32_t words[2] = { 9, 256 };

	CHECK(serve_start(&link, 0) && serve_listener(3), "the sequence");
	/* two buffers said, the first longer than the bytes there are */
	{
		uint32_t huge = 4000;

		memcpy(packed, &huge, 4);
		CHECK(serve_ask_raw(0, 0x00020200, packed, 40, 40) && serve_result == 14, "a length past the bytes: %d", serve_result);
		huge = 0xfffffff0u;
		memcpy(packed, &huge, 4);
		CHECK(serve_ask_raw(0, 0x00020200, packed, 40, 40) && serve_result == 14, "a length of 4 GB: %d", serve_result);
	}
	CHECK(logged("arguments that do not fit the 40 bytes"), "said: %s", log_text);
	/* a request that says more bytes of arguments than our room */
	CHECK(serve_ask_raw(0, 0x00020200, packed, 8, 5000) && serve_result == 14 && logged("more than our 4096"), "5000 bytes of arguments: %d", serve_result);
	/* a name without its NUL, a name with a control character, a name of 300 bytes, an empty one */
	{
		char name[400];
		uint32_t lengths[2] = { 8, 0 };
		const void *d[2] = { words, name };

		memset(name, 'a', sizeof(name));
		lengths[1] = 8;
		CHECK(serve_ask(0, 0x00020200, 2, d, lengths) && serve_result == 14, "no NUL: %d", serve_result);
		memcpy(name, "apps_std\n\0", 10);
		lengths[1] = 10;
		CHECK(serve_ask(0, 0x00020200, 2, d, lengths) && serve_result == 14, "a control character: %d", serve_result);
		memset(name, 'b', 399);
		name[399] = 0;
		lengths[1] = 400;
		packed[0] = 0;
		CHECK(serve_ask_raw(1, 0x1f020100, packed, 0, 0) && serve_result == 14, "nothing at all for a stat: %d", serve_result);
		{
			uint32_t w[2] = { 31, 399 }, l[2] = { 8, 400 };
			const void *dd[2] = { w, name };

			CHECK(serve_ask(1, 0x1f020100, 2, dd, l) && serve_result == 14, "a name of 399 bytes: %d", serve_result);
		}
		lengths[1] = 1;
		name[0] = 0;
		words[0] = 31;
		CHECK(serve_ask(1, 0x1f020100, 2, d, lengths) && serve_result == 2, "an empty name is not there: %d", serve_result);
	}
	/* a handle we do not have, a method we do not have, DMA handles in the scalars, too many buffers, too many outputs */
	CHECK(ask_name(7, 0x00020200, 9, 256, "x") && serve_result == 20, "an unknown handle: %d", serve_result);
	CHECK(ask_name(1, 0x0c020100, 12, 0, "x") && serve_result == 20, "an unknown method: %d", serve_result);
	CHECK(ask_name(0, 0x00020201, 9, 256, "apps_std") && serve_result == 14, "DMA handles in the scalars: %d", serve_result);
	CHECK(serve_ask_raw(1, 0x04090200, packed, 8, 8) && serve_result == 14, "nine buffers in: %d", serve_result);
	CHECK(ask_name(0, 0x00020500, 9, 256, "apps_std") && serve_result == 20, "five outputs: %d", serve_result);
	/* remotectl open with a room for the error text that is more than we have */
	CHECK(ask_name(0, 0x00020200, 9, 1u << 30, "apps_std") && serve_result == 14, "an error room of 1 GB: %d", serve_result);
	/* the files table: 16 open, the 17th refused, and the answer still goes */
	{
		uint32_t w[2] = { 0, 0 }, l[5] = { 8, 1, 2, 0, 2 };
		const char *name = "/vendor/etc/sensors/config/b.json";
		const void *d5[5] = { w, "", ":", name, "r" };

		l[3] = (uint32_t)strlen(name) + 1;
		for (unsigned i = 0; i < 16; i++) {
			CHECK(serve_ask(1, 0x13050100, 5, d5, l) && serve_result == 0 && out_word(0, 0) == i + 1, "open %u: %d", i, serve_result);
		}
		CHECK(serve_ask(1, 0x13050100, 5, d5, l) && serve_result == 2 && logged("all 16 files are open"), "the 17th: %d", serve_result);
	}
	CHECK(rpc.runs, "the thread goes on after all of it");
	serve_end(link);
}


static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "mi9t_image", mi9t_image },
	{ "relocatable_image", relocatable_image },
	{ "intent_answer_own_channel", intent_answer_own_channel },
	{ "intent_told_again", intent_told_again },
	{ "dsp_gives_up", dsp_gives_up },
	{ "dsp_text_filtered", dsp_text_filtered },
	{ "qrtr_hello_again", qrtr_hello_again },
	{ "extra_channels", extra_channels },
	{ "our_services", our_services },
	{ "no_services_by_default", no_services_by_default },
	{ "smp2p_entries", smp2p_entries },
	{ "smp2p_one_entry", smp2p_one_entry },
	{ "fastrpc_attach", fastrpc_attach },
	{ "fastrpc_attach_retried", fastrpc_attach_retried },
	{ "fastrpc_attach_unanswered", fastrpc_attach_unanswered },
	{ "fastrpc_no_memory", fastrpc_no_memory },
	{ "fastrpc_off", fastrpc_off },
	{ "fastrpc_listener", fastrpc_listener },
	{ "fastrpc_listener_init2", fastrpc_listener_init2 },
	{ "fastrpc_serve_register", fastrpc_serve_register },
	{ "fastrpc_serve_register_refused", fastrpc_serve_register_refused },
	{ "fastrpc_serve_level3_unchanged", fastrpc_serve_level3_unchanged },
	{ "fastrpc_serve_files", fastrpc_serve_files },
	{ "fastrpc_serve_malformed", fastrpc_serve_malformed },
	{ "fastrpc_log_off", fastrpc_log_off },
	{ "fastrpc_log_names", fastrpc_log_names },
	{ "link_interrupts", link_interrupts },
	{ "link_said_looks", link_said_looks_test },
	{ "link_woken_then_busy", link_woken_then_busy },
	{ "sense_wakes", sense_wakes },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			if (getenv("ADSP_TEST_LOG") != NULL) {
				fprintf(stderr, "%s\n", log_text);        /* (the driver's log of the run, for a failing scenario) */
			}
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
