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
void loader_return(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define __offsetof offsetof
#define os_atomic_load(pointer, order)          __atomic_load_n((pointer), __ATOMIC_SEQ_CST)
#define VM_WIMG_IO 2
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#define get adsp_get
#include "board/adsp.c"
#undef get
#undef printf

static int failures;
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
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
