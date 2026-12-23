/*
 * The video engine's driver (drivers/board/sm7150_venus.c: the Mi 9T's Venus, HFI generation 1) run as a host program, the
 * driver's source included unchanged. Its hardware is a model: the registers (the core's interrupt and status, the clock
 * controller's branches and GDSCs, read back as written), the SMMU (the pages shown to the core, and an access to one not
 * shown is a fault), the queue block shared with the firmware, and a firmware thread that reads the command queue and
 * answers in the firmware's own order and layout: late, not at all, with an error, out of order, or with a message whose
 * size is nonsense. What the core is started with (the power and TrustZone's PAS, which need the boot) is skipped: the
 * test starts from the step the boot reaches after it, hfi_start().
 *
 *   sm7150_venus_test SCENARIO      one scenario a process (no argument: the names)
 */
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#pragma GCC diagnostic ignored "-Wformat"
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "fakekernel.h"
#define trunc_page(x) ((vm_offset_t)(x) & ~(vm_offset_t)PAGE_MASK)
#define STARTUP(...)            /* (the boot's list: the test calls the steps itself) */
#define __startup_func
int clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result);
#include "board/board.c"
/* the driver's barriers are the ARM's ("dsb sy", "dmb sy"): on the host, a full fence. Only the driver's own text is
 * changed by the preprocessor here, the source is not. */
#ifndef __aarch64__
#define __asm__ hakios_host_barrier
#define hakios_host_barrier __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define volatile(...)
#endif
#include "board/sm7150_venus.c"
#ifndef __aarch64__
#undef volatile
#undef __asm__
#undef hakios_host_barrier
#endif

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the kernel's functions this one lacks, and the hardware's addresses as the test gives them ---------------------- */

int
clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result)
{
	*result = (uint64_t)interval * scale;
	return 0;
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int flags __unused) { return phys; }
void ml_io_unmap(vm_offset_t addr __unused, vm_size_t sz __unused) {}
uint64_t kvtophys(vm_offset_t va) { return (uint64_t)va; }      /* the test's memory is its own physical memory */
static uint64_t m_flushed;               /* bytes the driver flushed (the host has no stale lines to show) */
void flush_dcache64(uint64_t addr __unused, unsigned count, int phys __unused) { m_flushed += count; }
const uint8_t *hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size __unused, int *disk_out __unused) { return NULL; }
void HakiosVideoStart(void) {}

/* the buffers the kernel gives the driver: counted, so that a run that gives one back less shows */
static unsigned live_allocations;
int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	if (kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag) != KERN_SUCCESS) {
		return KERN_FAILURE;
	}
	live_allocations++;
	return KERN_SUCCESS;
}

void
kmem_free(void *map, vm_offset_t address, vm_size_t size)
{
	live_allocations--;
	free((void *)address);
	(void)map; (void)size;
}

/* the interrupt line and the TrustZone-free rpmh votes: the model keeps the handler and counts the votes */
static pthread_mutex_t m_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t m_cond;
static void (*m_handler)(void *context, uint32_t intid);
static void *m_handler_context;
static bool m_spi_masked;
static unsigned m_spi_attached, m_spi_unmasks;
static int m_votes;

kern_return_t
gic_v3_spi_attach(uint32_t intid __unused, bool edge __unused, void (*handler)(void *context, uint32_t intid), void *context)
{
	m_handler = handler;
	m_handler_context = context;
	m_spi_attached++;
	return KERN_SUCCESS;
}

void gic_v3_spi_mask(uint32_t intid __unused) { __atomic_store_n(&m_spi_masked, true, __ATOMIC_RELEASE); }
void
gic_v3_spi_unmask(uint32_t intid __unused)
{
	__atomic_store_n(&m_spi_masked, false, __ATOMIC_RELEASE);
	__atomic_fetch_add(&m_spi_unmasks, 1, __ATOMIC_RELAXED);
}

int hakios_rpmh_bcm_votes(const char *const *names __unused, unsigned n __unused, uint32_t vote) { m_votes += vote != 0 ? 1 : -1; return 0; }
int hakios_rpmh_crypto_vote_video(uint32_t vote) { m_votes += vote != 0 ? 1 : -1; return 0; }

/* ---- the SMMU: the pages shown to the core (4 KiB each), a page shown twice is refused by the map call ------------- */

struct hakios_smmu_space { int bank; };
static struct hakios_smmu_space m_space = { 3 };
static uint64_t m_pages[IOVA_SIZE >> 12];       /* the page's physical address, 0: not shown */
static unsigned m_shown_pages;
static unsigned m_sync_calls;

struct hakios_smmu_space *
hakios_sm7150_smmu_space(const uint32_t *sids __unused, const uint32_t *masks __unused, unsigned n __unused, uint64_t iova,
    uint64_t size)
{
	return iova == IOVA_BASE && size == IOVA_SIZE ? &m_space : NULL;
}

bool
hakios_sm7150_smmu_space_map(struct hakios_smmu_space *sp __unused, uint64_t iova, uint64_t pa, uint64_t bytes)
{
	uint64_t first = (iova - IOVA_BASE) >> 12;

	if (iova < IOVA_BASE || iova + bytes > IOVA_BASE + IOVA_SIZE || (bytes & 0xfff) != 0 || (pa & 0xfff) != 0) {
		return false;
	}
	for (uint64_t i = 0; i < bytes >> 12; i++) {
		if (m_pages[first + i] != 0) {
			return false;
		}
	}
	for (uint64_t i = 0; i < bytes >> 12; i++) {
		m_pages[first + i] = pa + (i << 12);
		m_shown_pages++;
	}
	return true;
}

bool
hakios_sm7150_smmu_space_set(struct hakios_smmu_space *sp __unused, uint64_t iova, uint64_t pa, uint64_t bytes)
{
	if (pa == ~0ull) {
		hakios_sm7150_smmu_space_unmap(sp, iova, bytes);
		return true;
	}
	if (iova < IOVA_BASE || iova + bytes > IOVA_BASE + IOVA_SIZE || (bytes & 0xfff) != 0 || (pa & 0xfff) != 0) {
		return false;
	}
	for (uint64_t i = 0; i < bytes >> 12; i++) {
		if (m_pages[((iova - IOVA_BASE) >> 12) + i] == 0) {
			m_shown_pages++;
		}
		m_pages[((iova - IOVA_BASE) >> 12) + i] = pa + (i << 12);
	}
	return true;
}

void
hakios_sm7150_smmu_space_unmap(struct hakios_smmu_space *sp __unused, uint64_t iova, uint64_t bytes)
{
	for (uint64_t i = 0; i < bytes >> 12 && iova >= IOVA_BASE; i++) {
		uint64_t at = ((iova - IOVA_BASE) >> 12) + i;

		if (m_pages[at] != 0) {
			m_pages[at] = 0;
			m_shown_pages--;
		}
	}
}

void hakios_sm7150_smmu_space_sync(struct hakios_smmu_space *sp __unused) { m_sync_calls++; }
int hakios_sm7150_smmu_space_bank(const struct hakios_smmu_space *sp) { return sp->bank; }
void
hakios_sm7150_smmu_space_fault(const struct hakios_smmu_space *sp __unused, uint32_t *fsr, uint64_t *far, uint32_t *gfsr,
    uint32_t *gfsynr1)
{
	*fsr = *gfsr = *gfsynr1 = 0;
	*far = 0;
}

/* the core's device addresses: the bytes of `bytes' from `iova', or NULL (a fault, counted) when a page is not shown */
static unsigned m_faults;
static uint8_t *
dev_addr(uint32_t iova, uint32_t bytes)
{
	uint64_t off = iova - IOVA_BASE;

	if (iova < IOVA_BASE || bytes == 0 || off + bytes > IOVA_SIZE) {
		m_faults++;
		return NULL;
	}
	for (uint64_t p = off >> 12; p <= (off + bytes - 1) >> 12; p++) {
		if (m_pages[p] == 0 || (p > (off >> 12) && m_pages[p] != m_pages[p - 1] + 0x1000)) {
			m_faults++;
			return NULL;
		}
	}
	return (uint8_t *)(uintptr_t)(m_pages[off >> 12] + (off & 0xfff));
}

/* the queue block: the driver's memory, the firmware's view of it through the same pointer */
static uint8_t *m_qb;
uint64_t
hakios_lowdma_take(size_t bytes, uint8_t **virt)
{
	void *memory = NULL;

	if (posix_memalign(&memory, PAGE_SIZE, bytes) != 0) {
		return 0;
	}
	memset(memory, 0, bytes);
	pthread_mutex_lock(&m_lock);
	m_qb = memory;
	pthread_mutex_unlock(&m_lock);
	*virt = memory;
	return (uint64_t)(uintptr_t)memory;
}

/* ---- the core's registers: a window per block, read back as written, and what the firmware makes of some of them ---- */

static uint32_t win_gcc[GCC_SIZE / 4], win_vcc[VCC_SIZE / 4], win_core[CORE_SIZE / 4], win_efuse[0x4000 / 4], win_smmu[PAGE_SIZE / 4];
static uint32_t *
reg_at(vm_offset_t a)
{
	if (a >= GCC_BASE && a < GCC_BASE + GCC_SIZE) return &win_gcc[(a - GCC_BASE) / 4];
	if (a >= VCC_BASE && a < VCC_BASE + VCC_SIZE) return &win_vcc[(a - VCC_BASE) / 4];
	if (a >= CORE_BASE && a < CORE_BASE + CORE_SIZE) return &win_core[(a - CORE_BASE) / 4];
	if (a >= 0x784000u && a < 0x788000u) return &win_efuse[(a - 0x784000u) / 4];
	if (a >= SMMU_BASE && a < SMMU_BASE + PAGE_SIZE) return &win_smmu[(a - SMMU_BASE) / 4];
	return NULL;
}

static bool m_mute;                     /* the firmware takes commands and never answers */
static bool m_init_error;               /* CTRL_INIT answers with an error */
static bool m_sync;                     /* answers are made inside the doorbell write, before it returns */
static uint64_t m_latency_ns;           /* each answer comes this late */
static bool m_no_irq;                   /* the messages come with no interrupt */
static uint32_t m_internal_size = 0x2000;   /* the internal buffers' size: 0 leaves none */
static uint32_t m_session_error_next;   /* an error event after the next frame (its code) */
static bool m_stray_before_init;        /* a frame nobody asked for, before the session's answer */
static uint32_t m_status;               /* CTRL_STATUS */
static uint32_t m_intr;                 /* WRAP_INTR_STATUS */
static bool m_doorbell;
static bool m_running;
static uint32_t m_w = 320, m_h = 240;   /* the stream's frame size, from the driver's property */
static unsigned m_frames_made, m_inputs_taken;
static uint32_t m_free_out[64];
static unsigned m_free_n;
static struct { uint32_t tag_hi, tag_lo; unsigned frame; } m_wait_out[64];
static unsigned m_wait_n;

/* the firmware's messages to the driver, in the order they are sent (due at `due' ns on our clock) */
struct m_msg { uint64_t due; uint32_t n; uint32_t w[80]; };
static struct m_msg m_out[256];
static unsigned m_out_head, m_out_tail;

static uint64_t
now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * NSEC_PER_SEC + (uint64_t)t.tv_nsec;
}

static void
m_send(const uint32_t *w, unsigned n, uint64_t delay)
{
	struct m_msg *m = &m_out[m_out_tail++ % 256];

	m->due = now_ns() + delay;
	m->n = n;
	memcpy(m->w, w, 4u * n);
}

/* the interrupt, as the line does it: asserted while an unmasked status bit is up, taken when the driver lets it through */
static void
m_fire(void)
{
	if (m_handler != NULL && !__atomic_load_n(&m_spi_masked, __ATOMIC_ACQUIRE) && (m_intr & ~win_core[WRAP_INTR_MASK / 4] & INTR_OURS)) {
		m_handler(m_handler_context, VENUS_IRQ_SPI + 32);
	}
}

static volatile uint32_t *dev_hdr(unsigned i) { return (volatile uint32_t *)(m_qb + QHDR0 + QHDR_SIZE * i); }
static volatile uint32_t *dev_ring(unsigned i) { return (volatile uint32_t *)(m_qb + QTBL_SIZE + QSIZE * i); }

/* a message onto the message queue (queue 1), the whole of it before the index moves, then the interrupt */
static void
dev_put(const uint32_t *w, unsigned n)
{
	volatile uint32_t *h = dev_hdr(1);
	uint32_t wi = h[QH_WRITE / 4];

	for (unsigned k = 0; k < n; k++) {
		dev_ring(1)[(wi + k) % QWORDS] = w[k];
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	h[QH_WRITE / 4] = (wi + n) % QWORDS;
	m_intr |= 0x4;
	if (!m_no_irq) {
		m_fire();
	}
}

/* the command queue (queue 0) as the firmware reads it: the next command into c, its size in words; false when none */
static bool
dev_take(uint32_t *c, unsigned *n)
{
	volatile uint32_t *h = dev_hdr(0);
	uint32_t r = h[QH_READ / 4], wi = h[QH_WRITE / 4], size, k;

	if (r == wi) {
		return false;
	}
	size = dev_ring(0)[r];
	k = size / 4;
	if (k == 0 || k > 64) {
		h[QH_READ / 4] = wi;
		return false;
	}
	for (uint32_t i = 0; i < k; i++) {
		c[i] = dev_ring(0)[(r + i) % QWORDS];
	}
	h[QH_READ / 4] = (r + k) % QWORDS;
	*n = k;
	return true;
}

/* one frame of the stream, into the output buffer the core was given: NV12 in the layout the driver reads */
static void
make_frame(uint32_t iova, unsigned frame, uint32_t tag_hi, uint32_t tag_lo)
{
	uint32_t stride = align_up(m_w, 128), scan = align_up(m_h, 32), need = stride * scan * 3 / 2;
	uint8_t *p = dev_addr(iova, need);

	if (p != NULL) {
		for (uint32_t r = 0; r < m_h; r++) {
			for (uint32_t c = 0; c < m_w; c++) {
				p[r * stride + c] = (uint8_t)(frame * 5 + r * 3 + c);
			}
		}
		for (uint32_t r = 0; r < m_h / 2; r++) {
			for (uint32_t c = 0; c < m_w; c++) {
				p[stride * scan + r * stride + c] = (uint8_t)(0x80 + frame + r + c);
			}
		}
	}
	(void)tag_hi; (void)tag_lo;
	m_frames_made++;
}

/* a decoded frame's message, for the output buffer `iova' (25 words, the driver's layout) */
static void
send_frame(uint32_t iova, uint32_t tag_hi, uint32_t tag_lo, unsigned frame, uint64_t delay)
{
	uint32_t stride = align_up(m_w, 128), scan = align_up(m_h, 32), need = stride * scan * 3 / 2;
	uint32_t w[25] = { 100, 0x221008u, SESSION_ID, 1, 0, 0, tag_hi, tag_lo, 0, 0, 0, 0, 0, need };

	make_frame(iova, frame, tag_hi, tag_lo);
	w[23] = iova;
	m_send(w, 25, delay);
}

static void
emit_frames(uint64_t delay)
{
	while (m_wait_n > 0 && m_free_n > 0) {
		uint32_t iova = m_free_out[--m_free_n];
		m_wait_n--;
		send_frame(iova, m_wait_out[m_wait_n].tag_hi, m_wait_out[m_wait_n].tag_lo, m_wait_out[m_wait_n].frame, delay);
		if (m_session_error_next != 0) {
			uint32_t e[6] = { 24, 0x21001u, SESSION_ID, 2, m_session_error_next, 0x1007 };

			m_send(e, 6, delay);
			m_session_error_next = 0;
		}
	}
}

/* the command's answer (or none), as the firmware makes it: the layouts are the driver's, from the HFI */
static void
fw_answer(const uint32_t *c, unsigned n, uint64_t delay)
{
	uint32_t w[80];

	(void)n;
	switch (c[1]) {
	case HFI_CMD_SYS_INIT:
		if (m_init_error) {
			break;
		}
		{
			const uint32_t s[7] = { 28, HFI_MSG_SYS_INIT_DONE, 0, 3, HFI_PROPERTY_PARAM_CODEC_SUPPORTED, 0x2002u, 0x2002u };

			m_send(s, 7, delay);
		}
		break;
	case HFI_CMD_SYS_GET_PROPERTY:
		memset(w, 0, sizeof(w));
		w[0] = 16 + 128;
		w[1] = HFI_MSG_SYS_PROPERTY_INFO;
		memcpy(&w[4], "model firmware 00040", 20);
		m_send(w, 4 + 32, delay);
		break;
	case HFI_CMD_SYS_SESSION_INIT: {
		if (m_stray_before_init) {
			uint32_t stray[25] = { 100, 0x221008u, SESSION_ID, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };

			stray[23] = 0x12345000u;        /* an output the driver never gave: nobody's frame */
			m_send(stray, 25, delay);
		}
		const uint32_t s[4] = { 16, HFI_MSG_SYS_SESSION_INIT_DONE, SESSION_ID, 0 };

		m_send(s, 4, delay);
		break;
	}
	case HFI_CMD_SYS_SESSION_END: {
		const uint32_t s[4] = { 16, HFI_MSG_SYS_SESSION_END_DONE, SESSION_ID, 0 };

		m_send(s, 4, delay);
		break;
	}
	case S_LOAD_RES: { const uint32_t s[4] = { 16, M_LOAD_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_START: { const uint32_t s[4] = { 16, M_START_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_STOP: { const uint32_t s[4] = { 16, M_STOP_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_FLUSH: { const uint32_t s[4] = { 16, M_FLUSH_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_REL_RES: { const uint32_t s[4] = { 16, M_RELRES_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_REL_BUFS: { const uint32_t s[4] = { 16, M_RELBUF_DONE, SESSION_ID, 0 }; m_send(s, 4, delay); break; }
	case S_ETB: {
		/* input back (packet_buffer's input at word 12), its frame queued for an output */
		const uint32_t s[10] = { 40, M_EBD, SESSION_ID, 0, c[3], c[4], c[5], c[12], 0, 0 };

		m_send(s, 10, delay);
		m_inputs_taken++;
		if (m_wait_n < 64) {
			m_wait_out[m_wait_n].tag_hi = c[3];
			m_wait_out[m_wait_n].tag_lo = c[4];
			m_wait_out[m_wait_n].frame = m_frames_made;
			m_wait_n++;
		}
		emit_frames(delay);
		break;
	}
	case S_FTB:
		if (c[3] == 1 && m_free_n < 64) {
			m_free_out[m_free_n++] = c[7];
		}
		emit_frames(delay);
		break;
	case S_GET_PROP:
		if (c[4] == P_BUF_REQ) {
			uint32_t stride = align_up(m_w, 128), scan = align_up(m_h, 32), need = stride * scan * 3 / 2;
			const uint32_t e[8][8] = {
				{ B_INPUT, 0x40000, 0, 4, 4, 0, 0, 0x80 },
				{ B_OUTPUT, need, 0, 4, 4, 0, 0, 0x80 },
				{ B_OUTPUT2, need, 0, 4, 4, 0, 0, 0x80 },
				{ 6, m_internal_size, 0, 1, 1, 0, 0, 0x80 }, { 7, m_internal_size, 0, 1, 1, 0, 0, 0x80 },
				{ 8, m_internal_size, 0, 1, 1, 0, 0, 0x80 }, { 4, m_internal_size, 0, 1, 1, 0, 0, 0x80 },
				{ 5, m_internal_size, 0, 1, 1, 0, 0, 0x80 },
			};

			memset(w, 0, sizeof(w));
			w[0] = 20 + 32 * 8;
			w[1] = M_PROP_INFO;
			w[2] = SESSION_ID;
			w[3] = 1;
			w[4] = P_BUF_REQ;
			memcpy(&w[5], e, sizeof(e));
			m_send(w, 5 + 8 * 8, delay);
		}
		break;
	case S_SET_PROP:
		if (c[4] == P_FRAME_SIZE && c[5] == B_OUTPUT2) {
			m_w = c[6];
			m_h = c[7];
		}
		break;
	default:
		break;
	}
}

static void
m_pump(void)
{
	uint32_t c[64];
	unsigned n;

	if (m_qb == NULL) {                     /* (no queue block yet: the driver has not started the HFI) */
		return;
	}
	while (dev_take(c, &n)) {
		if (!m_mute) {
			fw_answer(c, n, m_latency_ns);
		}
	}
	for (;;) {
		struct m_msg *m;
		uint64_t now = now_ns();

		if (m_out_head == m_out_tail) {
			break;
		}
		m = &m_out[m_out_head % 256];
		if (m->due > now) {
			break;
		}
		m_out_head++;
		dev_put(m->w, m->n);
	}
}

/* the firmware: a thread that wakes for the doorbell and to send what is due, or inline in sync mode */
static void *
m_thread(void *arg __unused)
{
	pthread_mutex_lock(&m_lock);
	while (m_running) {
		struct timespec t;

		clock_gettime(CLOCK_REALTIME, &t);
		t.tv_nsec += 1000000;
		if (t.tv_nsec >= 1000000000) {
			t.tv_sec++;
			t.tv_nsec -= 1000000000;
		}
		if (!m_doorbell) {
			pthread_cond_timedwait(&m_cond, &m_lock, &t);
		}
		m_doorbell = false;
		m_pump();
	}
	pthread_mutex_unlock(&m_lock);
	return NULL;
}

/* (a one-shot action at the next read of a register: between the driver's look at a queue and its wait) */
static void (*m_at_read)(void);

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t *r, v;

	if (m_at_read != NULL && address == GCC_BASE + GCC_VIDEO_AHB) {
		void (*now)(void) = m_at_read;

		m_at_read = NULL;
		now();
	}
	pthread_mutex_lock(&m_lock);
	r = reg_at(address);
	if (r == NULL) {
		pthread_mutex_unlock(&m_lock);
		CHECK(0, "a read of %#lx, which is no register of the block", (unsigned long)address);
		return 0;
	}
	if (address == CORE_BASE + WRAP_INTR_STATUS) {
		v = m_intr;
	} else if (address == CORE_BASE + CTRL_STATUS) {
		v = m_status;
	} else {
		v = *r;
	}
	pthread_mutex_unlock(&m_lock);
	return v;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t *r;

	pthread_mutex_lock(&m_lock);
	r = reg_at(address);
	if (r == NULL) {
		pthread_mutex_unlock(&m_lock);
		CHECK(0, "a write to %#lx, which is no register of the block", (unsigned long)address);
		return;
	}
	if (address == CORE_BASE + CTRL_INIT && value != 0) {
		m_status = m_init_error ? (ST_ERROR | (4u << 1)) : ST_INIT;
	} else if (address == CORE_BASE + WRAP_INTR_CLEAR) {
		m_intr &= ~value;
	} else if (address == CORE_BASE + IC_SOFTINT && (value & SOFTINT_H2A) != 0) {
		if (m_sync) {
			m_pump();
		} else {
			m_doorbell = true;
			pthread_cond_signal(&m_cond);
		}
	} else {
		*r = value;
	}
	pthread_mutex_unlock(&m_lock);
}

/* ---- the scenarios' setup --------------------------------------------------------------------------------------- */

static pthread_t m_thread_id;

static void
model_start(void)
{
	pthread_cond_init(&m_cond, NULL);
	m_running = true;
	win_vcc[GDSC_MVSC / 4] = GDSC_PWR_ON;   /* the video GDSCs are on: the boot left them so */
	win_vcc[GDSC_MVS0 / 4] = GDSC_PWR_ON;
	m_qb = NULL;
	pthread_create(&m_thread_id, NULL, m_thread, NULL);
}

/* the boot's steps after the firmware (venus_thread): the registers mapped, the HFI brought up; svc_up when it answers */
static bool
bring_up(void)
{
	gcc = ml_io_map(GCC_BASE, GCC_SIZE);
	vcc = ml_io_map(VCC_BASE, VCC_SIZE);
	core = ml_io_map(CORE_BASE, CORE_SIZE);
	efuse = ml_io_map(trunc_page(EFUSE_VIDEO), PAGE_SIZE) + (EFUSE_VIDEO & PAGE_MASK);
	smmu = ml_io_map(SMMU_BASE, PAGE_SIZE);
	if (!hfi_start()) {
		return false;
	}
	core_on = true;
	svc_up = true;
	return true;
}

static uint64_t
ms_since(uint64_t t0)
{
	return (now_ns() - t0) / 1000000;
}

static bool
frame_is(const struct hakios_venus_dst *d, unsigned frame, uint32_t w, uint32_t h)
{
	for (uint32_t r = 0; r < h; r++) {
		for (uint32_t c = 0; c < w; c++) {
			if (d->y[r * w + c] != (uint8_t)(frame * 5 + r * 3 + c)) return false;
		}
	}
	for (uint32_t r = 0; r < h / 2; r++) {
		for (uint32_t c = 0; c < w; c++) {
			if (d->c[r * w + c] != (uint8_t)(0x80 + frame + r + c)) return false;
		}
	}
	return true;
}

static uint8_t clip[64];

/* one access unit in, one frame out (its tag and its pixels checked) */
static bool
decode_and_take(uint32_t w, uint32_t h, unsigned i)
{
	static uint8_t y[1920 * 1088 * 2], c[1920 * 1088];      /* (1080x2340 too) */
	struct hakios_venus_dst d = { y, c, w, w, h, h / 2 };
	uint64_t tag = (uint64_t)(i + 1) << 32 | (100 + i);     /* (both words of it) */
	uint32_t flags = 0, size = 0;
	int r;

	clip[0] = (uint8_t)i;
	r = hakios_venus_decode((uint64_t)(uintptr_t)clip, sizeof(clip), tag, 0);
	CHECK(r == 0, "decode %u: %d", i, r);
	uint64_t got = 0;
	m_flushed = 0;
	r = hakios_venus_frame(500, &d, &got, &flags, &size);
	CHECK(r == 0, "frame %u: %d", i, r);
	CHECK(m_flushed >= w * h * 3 / 2, "frame %u read past the cache's stale lines: %llu bytes flushed", i, (unsigned long long)m_flushed);
	CHECK(got == tag, "frame %u carries tag %llu, not %llu (the decode order)", i, (unsigned long long)got, (unsigned long long)tag);
	CHECK(size == ((w << 16) | h), "frame %u size %#x", i, size);
	CHECK(frame_is(&d, i, w, h), "frame %u pixels are not the frame the stream made", i);
	return r == 0 && got == tag;
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------ */

static void
sc_start(void)
{
	CHECK(bring_up(), "the HFI does not come up (SYS_INIT answered)");
	CHECK(codec_dec_mask == 0x2002 && codec_enc_mask == 0x2002, "codec masks %#x %#x", codec_dec_mask, codec_enc_mask);
	CHECK(irq_on && m_spi_attached == 1, "the core's interrupt is not attached and used");
	CHECK(m_status == ST_INIT, "CTRL_STATUS %#x after the init", m_status);
}

static void
sc_session_frames(void)
{
	uint64_t base;

	CHECK(bring_up(), "bring-up");
	base = m_shown_pages;
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open 320x240");
	for (unsigned i = 0; i < 20; i++) {     /* (more than there are buffers: each is given back) */
		decode_and_take(320, 240, i);
	}
	static uint8_t big[0x40000 + 1];        /* one byte more than the input buffers the firmware asked for */
	CHECK(hakios_venus_decode((uint64_t)(uintptr_t)big, sizeof(big), 99, 0) == E2BIG, "an access unit larger than its buffer is not refused");
	hakios_venus_close();
	CHECK(!dc.service && nmems == 0, "the session is not closed: service %d, %d buffers", dc.service, nmems);
	CHECK(m_shown_pages == base, "%u pages still shown to the core after the close (%llu before)", m_shown_pages,
	    (unsigned long long)base);
	CHECK(m_faults == 0, "%u accesses by the core to a page not shown", m_faults);
}

static void
sc_second_session_refused(void)
{
	CHECK(bring_up(), "bring-up");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "first open");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == EBUSY, "a second session while one is open is not refused");
	CHECK(hakios_venus_open(640, 480, 0, HFI_CODEC_HEVC) == EBUSY, "a HEVC session while one is open is not refused");
	decode_and_take(320, 240, 0);
	hakios_venus_close();
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "no session after the first one closed");
	hakios_venus_close();
}

/* the firmware goes silent after a session is open: each wait ends, the close comes back soon, and nothing is left open */
static void
sc_firmware_silent(void)
{
	uint64_t t0;
	int r;

	m_internal_size = 0;
	CHECK(bring_up(), "bring-up");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open");
	m_mute = true;
	for (unsigned i = 0; i < 6; i++) {
		uint8_t b[64] = { 0 };

		r = hakios_venus_decode((uint64_t)(uintptr_t)b, sizeof(b), i, 0);
		if (r != 0) {
			break;
		}
	}
	CHECK(r == EAGAIN, "a decode with no input back returned %d, not EAGAIN", r);
	t0 = now_ns();
	hakios_venus_close();
	CHECK(ms_since(t0) < 1500, "the close with a silent firmware took %llu ms (each of its waits ends after 1 s)",
	    (unsigned long long)ms_since(t0));
	CHECK(!dc.service, "the session is still open after the close");
	t0 = now_ns();
	r = hakios_venus_open(320, 240, 0, HFI_CODEC_H264);
	CHECK(r != 0 && ms_since(t0) < 3000, "a new session on a core that stopped answering: %d in %llu ms", r,
	    (unsigned long long)ms_since(t0));
	hakios_venus_close();
}

static void
sc_session_error_mid_frames(void)
{
	uint8_t b[64] = { 0 };
	struct hakios_venus_dst d;
	static uint8_t y[320 * 240], c[320 * 120];
	uint64_t tag = 0, t0;
	uint32_t flags = 0, size = 0;
	int r;

	CHECK(bring_up(), "bring-up");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open");
	d = (struct hakios_venus_dst){ y, c, 320, 320, 240, 120 };
	CHECK(hakios_venus_decode((uint64_t)(uintptr_t)b, sizeof(b), 7, 0) == 0, "decode");
	m_session_error_next = 0x100e;          /* HFI_ERR_SESSION_CMDSIZE, after the frame */
	t0 = now_ns();
	r = hakios_venus_frame(500, &d, &tag, &flags, &size);
	CHECK(r == EIO, "the frame of the error came back %d, not EIO", r);
	CHECK(hakios_venus_decode((uint64_t)(uintptr_t)b, sizeof(b), 8, 0) == EIO, "a decode after the session error is not refused");
	CHECK(ms_since(t0) < 1000, "the error took %llu ms to come out", (unsigned long long)ms_since(t0));
	hakios_venus_close();
	CHECK(!dc.service, "the session is still open after the close");
}

/* a message whose words are not all there: the driver must not take it (the firmware writes the words, then the index) */
static void
put_raw(const uint32_t *w, unsigned published)
{
	volatile uint32_t *h = dev_hdr(1);
	uint32_t wi = h[QH_WRITE / 4];

	for (unsigned k = 0; k < published; k++) {
		dev_ring(1)[(wi + k) % QWORDS] = w[k];
	}
	h[QH_WRITE / 4] = (wi + published) % QWORDS;
	m_intr |= 0x4;
}

static void
sc_nonsense_size_zero(void)
{
	const uint32_t w[2] = { 0, 0 };

	CHECK(bring_up(), "bring-up");
	put_raw(w, 2);
	CHECK(!q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "a zero-sized message was taken");
	CHECK(q_hdr(1)[QH_READ / 4] == q_hdr(1)[QH_WRITE / 4], "the queue is not drained after the broken message");
}

static void
sc_nonsense_size_past_end(void)
{
	/* the size says ten words; the firmware has written four: the driver must wait for the rest, not take stale words */
	const uint32_t w[10] = { 40, HFI_MSG_SYS_SESSION_END_DONE, SESSION_ID, 0 };
	volatile uint32_t *h;

	CHECK(bring_up(), "bring-up");
	m_no_irq = true;
	put_raw(w, 4);
	m_no_irq = false;
	CHECK(!q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "a message its firmware had not finished writing was taken");
	h = q_hdr(1);
	CHECK(h[QH_READ / 4] <= h[QH_WRITE / 4] || h[QH_WRITE / 4] == 0,
	    "the read index went past the write index (read %u, write %u)", h[QH_READ / 4], h[QH_WRITE / 4]);
}

static void
sc_nonsense_size_short_stale_type(void)
{
	/* a message of one word (its size only) after one of the wanted type: its type is the old message's, not its own */
	const uint32_t done[4] = { 16, HFI_MSG_SYS_SESSION_END_DONE, SESSION_ID, 0 }, junk[1] = { 4 };

	CHECK(bring_up(), "bring-up");
	put_raw(done, 4);
	CHECK(q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "the first message was not taken");
	put_raw(junk, 1);
	CHECK(!q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "a message of one word was taken as the one before it");
}

static void
sc_nonsense_size_huge(void)
{
	const uint32_t w[2] = { 0x7ffffff0u, HFI_MSG_SYS_SESSION_END_DONE };
	const uint32_t done[4] = { 16, HFI_MSG_SYS_SESSION_END_DONE, SESSION_ID, 0 };

	CHECK(bring_up(), "bring-up");
	put_raw(w, 2);
	CHECK(!q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "a message of a huge size was taken");
	put_raw(done, 4);
	CHECK(q_wait(HFI_MSG_SYS_SESSION_END_DONE, 100), "the queue does not carry on after a huge size");
}

/* the answer and its interrupt come after the driver has looked at the queue and before it waits: the wait takes the
 * answer at once (the interrupt's flag is seen; a wait that blocks costs the driver's 20 ms poll interval) */
static void
answer_now(void)
{
	const uint32_t done[4] = { 16, HFI_MSG_SYS_SESSION_END_DONE, SESSION_ID, 0 };

	pthread_mutex_lock(&m_lock);
	dev_put(done, 4);
	pthread_mutex_unlock(&m_lock);
}

static void
sc_interrupt_before_wait(void)
{
	uint64_t t0;

	CHECK(bring_up(), "bring-up");
	m_mute = true;
	CHECK(q_write((const uint32_t[3]){ 12, HFI_CMD_SYS_SESSION_END, SESSION_ID }), "the command is not queued");
	usleep(20000);                          /* (the firmware has the command, and answers nothing) */
	m_at_read = answer_now;
	t0 = now_ns();
	CHECK(q_wait(HFI_MSG_SYS_SESSION_END_DONE, 1000), "the answer that came in the gap is not taken");
	CHECK(ms_since(t0) < 10, "the answer came in the gap, and the wait took %llu ms", (unsigned long long)ms_since(t0));
	CHECK(irq_missed == 0, "%u messages came with no interrupt to wake the wait", irq_missed);
	CHECK(irq_count > 0, "no interrupt was taken");
	m_mute = false;
}

/* the buffer sizes at the limits: a stream of each size is decoded, or refused where the format refuses it */
static void
sc_size(uint32_t w, uint32_t h, int want_open)
{
	int r;

	CHECK(bring_up(), "bring-up");
	m_w = w;
	m_h = h;
	r = hakios_venus_open(w, h, 0, HFI_CODEC_H264);
	if (want_open != 0) {
		CHECK(r == 0, "open %ux%u: %d", w, h, r);
		if (r == 0) {
			decode_and_take(w, h, 0);
			decode_and_take(w, h, 1);
			hakios_venus_close();
		}
	} else {
		CHECK(r == EINVAL, "open %ux%u: %d, not refused (EINVAL)", w, h, r);
		if (r == 0) {
			hakios_venus_close();
		}
	}
}

/* open and close again and again: nothing of the session is kept, neither buffers, pages nor kernel memory */
static void
sc_open_close_many(void)
{
	uint64_t base;
	unsigned live0;

	CHECK(bring_up(), "bring-up");
	base = m_shown_pages;
	live0 = live_allocations;
	for (unsigned i = 0; i < 10; i++) {
		CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open %u", i);
		decode_and_take(320, 240, i);
		hakios_venus_close();
		CHECK(nmems == 0 && m_shown_pages == base, "cycle %u: %d buffers, %u pages shown (%llu at the start)", i, nmems,
		    m_shown_pages, (unsigned long long)base);
		CHECK(live_allocations == live0, "cycle %u: %u kernel allocations kept (%u at the start)", i, live_allocations, live0);
	}
}

/* the firmware answers late: 300 ms each, the driver's waits still hold, and the stream decodes */
static void
sc_late_answer(void)
{
	m_latency_ns = 300 * 1000000ull;
	CHECK(bring_up(), "bring-up with a late firmware");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open with a late firmware");
	decode_and_take(320, 240, 0);
	hakios_venus_close();
}

/* answers out of order: a frame for no buffer of ours comes before the session's answer, and is passed over */
static void
sc_out_of_order(void)
{
	CHECK(bring_up(), "bring-up");
	m_stray_before_init = true;
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open with a stray message first");
	m_stray_before_init = false;
	decode_and_take(320, 240, 0);
	hakios_venus_close();
}

/* the firmware's error at its start: the core is not brought up, nothing is opened on it */
static void
sc_init_error(void)
{
	m_init_error = true;
	CHECK(!bring_up(), "the core came up after an error at its start");
	CHECK(!svc_up, "the service is up after the failed start");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) != 0, "a session was opened on a core that did not start");
	CHECK(!dc.service, "a session is open after the refused open");
}

/* the watchdog bites during a session: the frame call gives up, the close does not wait on the dead core */
static void
sc_watchdog(void)
{
	uint8_t b[64] = { 0 };
	struct hakios_venus_dst d;
	static uint8_t y[320 * 240], c[320 * 120];
	uint64_t tag = 0, t0;
	uint32_t flags = 0, size = 0;

	CHECK(bring_up(), "bring-up");
	CHECK(hakios_venus_open(320, 240, 0, HFI_CODEC_H264) == 0, "open");
	CHECK(hakios_venus_decode((uint64_t)(uintptr_t)b, sizeof(b), 1, 0) == 0, "decode");
	d = (struct hakios_venus_dst){ y, c, 320, 320, 240, 120 };
	m_mute = true;
	pthread_mutex_lock(&m_lock);
	m_intr |= INTR_WATCHDOG;
	m_fire();
	pthread_mutex_unlock(&m_lock);
	CHECK(hakios_venus_frame(200, &d, &tag, &flags, &size) != 0, "a frame came from a core whose watchdog bit");
	t0 = now_ns();
	hakios_venus_close();
	CHECK(ms_since(t0) < 1000, "the close after the watchdog took %llu ms", (unsigned long long)ms_since(t0));
	CHECK(!dc.service, "the session is still open after the close");
}

int
main(int argc, char **argv)
{
	static const char *const names[] = {
		"start", "session_frames", "second_session_refused", "firmware_silent", "session_error_mid_frames",
		"nonsense_size_zero", "nonsense_size_past_end", "nonsense_size_short_stale_type", "nonsense_size_huge",
		"size_320x240", "size_1920x1080", "size_1080x2340", "size_odd_321x241", "open_close_many", "late_answer",
		"out_of_order", "init_error", "watchdog", "interrupt_before_wait",
	};
	const char *which = argc > 1 ? argv[1] : NULL;
	bool known = false;

	if (which == NULL) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			printf("%s\n", names[i]);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		known |= strcmp(which, names[i]) == 0;
	}
	if (!known) {
		fprintf(stderr, "no scenario %s\n", which);
		return 2;
	}
	freopen("/dev/null", "w", stdout);      /* the driver's log: not here */
	board = "davinci";
	(void)hakios_board();
	model_start();
	if (strcmp(which, "never") == 0) hakios_venus_sm7150_init();
	if (strcmp(which, "start") == 0) sc_start();
	else if (strcmp(which, "session_frames") == 0) sc_session_frames();
	else if (strcmp(which, "second_session_refused") == 0) sc_second_session_refused();
	else if (strcmp(which, "firmware_silent") == 0) sc_firmware_silent();
	else if (strcmp(which, "session_error_mid_frames") == 0) sc_session_error_mid_frames();
	else if (strcmp(which, "nonsense_size_zero") == 0) sc_nonsense_size_zero();
	else if (strcmp(which, "nonsense_size_past_end") == 0) sc_nonsense_size_past_end();
	else if (strcmp(which, "nonsense_size_short_stale_type") == 0) sc_nonsense_size_short_stale_type();
	else if (strcmp(which, "nonsense_size_huge") == 0) sc_nonsense_size_huge();
	else if (strcmp(which, "size_320x240") == 0) sc_size(320, 240, 1);
	else if (strcmp(which, "size_1920x1080") == 0) sc_size(1920, 1080, 1);
	else if (strcmp(which, "size_1080x2340") == 0) sc_size(1080, 2340, 1);
	else if (strcmp(which, "size_odd_321x241") == 0) sc_size(321, 241, 0);
	else if (strcmp(which, "open_close_many") == 0) sc_open_close_many();
	else if (strcmp(which, "late_answer") == 0) sc_late_answer();
	else if (strcmp(which, "out_of_order") == 0) sc_out_of_order();
	else if (strcmp(which, "init_error") == 0) sc_init_error();
	else if (strcmp(which, "watchdog") == 0) sc_watchdog();
	else sc_interrupt_before_wait();
	fprintf(stderr, "%s: %s\n", which, failures ? "FAILED" : "ok");
	fflush(stderr);
	_exit(failures ? 1 : 0);
}
