/*
 * Boot-arg sctrace=<procname> (default off): count the BSD system calls and the Mach traps of the threads of one
 * process, by number, and for the mach_msg traps by destination, to find the call that loops.
 *
 * The motivation: audiomxd's MediaExperience DiscoveryManagerSerializationQueue thread burns 1.5 to 3.7 s of CPU per
 * 5 s, about 60% of it inside system calls (davinci-data/work/hitches/starve-1216/AUDIOMXD.md). Its user-space
 * stacks do not say which call it is, so this counts them.
 *
 *   sctrace=audiomxd        the process, by the first 16 characters of its name (absent or empty: off)
 *
 * The hooks (one predicted-false branch each when off): unix_syscall (bsd/dev/arm/systemcalls.c) counts a BSD
 * call on entry; mach_syscall (osfmk/arm64/bsd_arm64.c) counts a Mach trap after its arguments are fetched.
 * A mach_msg trap (31 mach_msg_trap, 32 mach_msg_overwrite_trap, 47 mach_msg2_trap, numbered as the trap table
 * numbers them) with MACH_SEND_MSG counts its destination: the kobject type of the remote port (io_type of a port
 * that is a kernel object), or the name of the task whose receive right it is (a send right to another task's
 * port), or "none" when the port is in no space, or "recv" when the call only receives or the header cannot be read.
 *
 * Every 5 s, for each thread of the process with more than 200 calls in the window, three lines (the top 12 of each,
 * by count):
 *   sctrace: tid 3545 calls 1234 bsd: 98=900 4=20 ...
 *   sctrace: tid 3545 calls 1234 mach: 31=800 ...
 *   sctrace: tid 3545 calls 1234 msg: kotype 13=800 proc backboardd=12 recv=3 ...
 * A BSD number is the syscall number, a Mach number the trap table's. "lost" counts the calls of threads that found
 * no free slot (8 threads), "over" those with no free number (64 per table).
 *
 * Locking: none on the counting path. Each slot is written only by the thread that owns it (a syscall runs on one
 * thread); a slot is claimed by a compare-and-swap of its thread pointer. The reporter reads and clears the slots
 * without a lock, so a count made while it clears can be lost, and it can read a half-written number. That is
 * accepted for a diagnostic. The destination lookup takes the port's lock (ipc_port_translate_send, which returns
 * it locked, and is unlocked here), as ipc does; the receiver task's name is read without a lock. The hook never
 * sleeps.
 *
 * The reporter is a kernel thread started from cpufreq.c, with the other amp reporters. It finds the process once
 * every 5 s by its name (under tasks_threads_lock, as hakios_amp.c does) and keeps a reference to its task; the
 * hook compares the thread's task with that pointer and never looks at the name.
 */
#include <kern/kern_types.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <kern/queue.h>
#include <ipc/ipc_port.h>
#include <ipc/ipc_space.h>
#include <mach/message.h>
#include <mach/vm_types.h>
#include <mach/kern_return.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <os/atomic_private.h>
#include <sys/systm.h>
#include <libkern/copyio.h>      /* copyin() */
#include <string.h>

extern void loader_log_line(const char *line);

#define SCT_PERIOD_MS  5000
#define SCT_HOT        200      /* calls in a window for a thread to be reported */
#define SCT_TOP        12
#define SCT_THREADS    8
#define SCT_NUMS       64       /* distinct numbers (or destinations) per thread and table */
#define SCT_NAME       17       /* MAXCOMLEN + 1 */

/* the keys of the destinations of a mach_msg trap: the kind in bits 32 and up, the kobject type or a name hash below */
#define SCT_KIND_KOT   1
#define SCT_KIND_PROC  2
#define SCT_KIND_NONE  3
#define SCT_KIND_RECV  4
#define SCT_KEY(kind, low)  (((uint64_t)(kind) << 32) | (uint32_t)(low))

struct sct_cnt {
	uint64_t key;                   /* 0: free; bsd and mach keys are number + 1 */
	uint32_t n;
};

struct sct_slot {
	_Atomic uintptr_t thread;       /* the owning thread; 0 free (claimed by compare-and-swap) */
	uint32_t tid;
	uint32_t calls, over;
	struct sct_cnt bsd[SCT_NUMS], mach[SCT_NUMS], msg[SCT_NUMS];
	char msg_name[SCT_NUMS][SCT_NAME];      /* the process name of a SCT_KIND_PROC key */
};

bool hakios_sctrace_on;                 /* read by the hooks; set once, at boot, by hakios_sctrace_start() */
static char sct_name[SCT_NAME];         /* the process named by sctrace= */
static _Atomic uintptr_t sct_target;    /* its task (compared by the hooks, never dereferenced there) */
static task_t sct_task;                 /* the reference the reporter holds on it */
static struct sct_slot sct_slots[SCT_THREADS];
static _Atomic uint32_t sct_lost;

static struct sct_slot *
sct_slot_for(thread_t th)
{
	uintptr_t me = (uintptr_t)th;

	for (int i = 0; i < SCT_THREADS; i++) {
		if (os_atomic_load(&sct_slots[i].thread, relaxed) == me) {
			return &sct_slots[i];
		}
	}
	for (int i = 0; i < SCT_THREADS; i++) {
		uintptr_t expected = 0;

		if (os_atomic_cmpxchg(&sct_slots[i].thread, expected, me, acquire)) {
			sct_slots[i].tid = (uint32_t)thread_tid(th);
			return &sct_slots[i];
		}
	}
	os_atomic_inc(&sct_lost, relaxed);
	return NULL;
}

static void
sct_bump(struct sct_cnt *tab, uint64_t key, const char *name, char names[][SCT_NAME], uint32_t *over)
{
	for (int i = 0; i < SCT_NUMS; i++) {
		if (tab[i].key == key) {
			tab[i].n++;
			return;
		}
	}
	for (int i = 0; i < SCT_NUMS; i++) {
		if (tab[i].key == 0) {
			tab[i].key = key;
			tab[i].n = 1;
			if (names != NULL) {
				strlcpy(names[i], name != NULL ? name : "", SCT_NAME);
			}
			return;
		}
	}
	(*over)++;
}

static uint32_t
sct_hash(const char *s)
{
	uint32_t h = 2166136261u;

	for (; *s != 0; s++) {
		h = (h ^ (uint8_t)*s) * 16777619u;
	}
	return h;
}

/* A BSD system call, on entry (unix_syscall). */
void
hakios_sctrace_bsd(thread_t th, unsigned int code)
{
	struct sct_slot *s;

	if ((uintptr_t)get_threadtask(th) != os_atomic_load(&sct_target, relaxed)) {
		return;
	}
	if ((s = sct_slot_for(th)) == NULL) {
		return;
	}
	s->calls++;
	sct_bump(s->bsd, (uint64_t)code + 1, NULL, NULL, &s->over);
}

/*
 * The destination of a mach_msg trap whose header is at msg, when the call sends (option & MACH_SEND_MSG). The
 * port is locked by ipc_port_translate_send and unlocked here; the receiver's name is copied while it is locked.
 */
static void
sct_msg_dest(struct sct_slot *s, uint64_t msg, uint64_t option)
{
	mach_msg_header_t hdr;
	ipc_port_t port = IPC_PORT_NULL;
	uint64_t key = SCT_KEY(SCT_KIND_RECV, 0);
	char name[SCT_NAME] = "";

	if (!(option & MACH_SEND_MSG) || copyin((user_addr_t)msg, &hdr, sizeof(hdr)) != 0) {
		goto done;
	}
	if (ipc_port_translate_send(current_space(), hdr.msgh_remote_port, &port) != KERN_SUCCESS) {
		key = SCT_KEY(SCT_KIND_NONE, 0);
		goto done;
	}
	if (io_is_kobject(ip_to_object(port))) {
		key = SCT_KEY(SCT_KIND_KOT, io_type(ip_to_object(port)));
	} else if (ip_in_a_space(port) && port->ip_receiver != NULL && port->ip_receiver->is_task != TASK_NULL) {
		const char *n = task_best_name(port->ip_receiver->is_task);

		strlcpy(name, n != NULL ? n : "?", SCT_NAME);
		key = SCT_KEY(SCT_KIND_PROC, sct_hash(name));
	} else {
		key = SCT_KEY(SCT_KIND_NONE, 0);
	}
	ip_mq_unlock(port);
done:
	sct_bump(s->msg, key, name, s->msg_name, &s->over);
}

/* A Mach trap, after its arguments are fetched (mach_syscall): arg1 and arg2 are the trap's first two arguments. */
void
hakios_sctrace_mach(thread_t th, unsigned int call, uint64_t arg1, uint64_t arg2)
{
	struct sct_slot *s;

	if ((uintptr_t)get_threadtask(th) != os_atomic_load(&sct_target, relaxed)) {
		return;
	}
	if ((s = sct_slot_for(th)) == NULL) {
		return;
	}
	s->calls++;
	sct_bump(s->mach, (uint64_t)call + 1, NULL, NULL, &s->over);
	if (call == 31 || call == 32 || call == 47) {
		/* mach_msg_trap, mach_msg_overwrite_trap, mach_msg2_trap: the header (or its data) at arg1, the option at arg2 */
		sct_msg_dest(s, arg1, arg2);
	}
}

/* The indices of the SCT_TOP largest entries of tab, by count, into out; the number taken. */
static int
sct_top(const struct sct_cnt *tab, int *out)
{
	uint64_t taken = 0;
	int k;

	for (k = 0; k < SCT_TOP; k++) {
		int best = -1;

		for (int i = 0; i < SCT_NUMS; i++) {
			if (tab[i].key != 0 && !(taken & (1ull << i)) && (best < 0 || tab[i].n > tab[best].n)) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		taken |= 1ull << best;
		out[k] = best;
	}
	return k;
}

static void
sct_say(const char *line)
{
	loader_log_line(line);
	printf("%s", line);
}

/* One line of a slot: the top entries of tab. */
static void
sct_line(const char *what, const struct sct_slot *s, const struct sct_cnt *tab, const char names[][SCT_NAME], uint32_t over)
{
	char line[400];
	int top[SCT_TOP], k, n = sct_top(tab, top);
	size_t used = (size_t)snprintf(line, sizeof(line), "sctrace: tid %u calls %u %s:", s->tid, s->calls, what);

	for (k = 0; k < n && used < sizeof(line) - 64; k++) {
		const struct sct_cnt *c = &tab[top[k]];
		uint64_t kind = c->key >> 32;
		int w;

		if (names == NULL) {
			w = snprintf(line + used, sizeof(line) - used, " %u=%u", (unsigned)(c->key - 1), c->n);
		} else if (kind == SCT_KIND_PROC) {
			w = snprintf(line + used, sizeof(line) - used, " proc %s=%u", names[top[k]], c->n);
		} else if (kind == SCT_KIND_KOT) {
			w = snprintf(line + used, sizeof(line) - used, " kotype %u=%u", (unsigned)(c->key & 0xffffffffu), c->n);
		} else {
			w = snprintf(line + used, sizeof(line) - used, " %s=%u", kind == SCT_KIND_NONE ? "none" : "recv", c->n);
		}
		if (w > 0) {
			used += (size_t)w;
		}
	}
	if (over != 0) {
		used += (size_t)snprintf(line + used, sizeof(line) - used, " over=%u", over);
	}
	if (used > sizeof(line) - 2) {
		used = sizeof(line) - 2;
	}
	line[used] = '\n';
	line[used + 1] = 0;
	sct_say(line);
}

/*
 * Every SCT_PERIOD_MS: print each slot's thread if it made more than SCT_HOT calls, then clear every slot (a thread
 * claims a slot again with its next call). The slots are read in place: the reporter's stack is too small to copy them.
 */
static void
sct_report(void)
{
	uint32_t lost = os_atomic_xchg(&sct_lost, 0, relaxed);

	if (lost != 0) {
		char line[120];

		snprintf(line, sizeof(line), "sctrace: lost %u calls (no free thread slot of %d)\n", lost, SCT_THREADS);
		sct_say(line);
	}
	for (int i = 0; i < SCT_THREADS; i++) {
		struct sct_slot *s = &sct_slots[i];

		if (os_atomic_load(&s->thread, relaxed) != 0 && s->calls > SCT_HOT) {
			sct_line("bsd", s, s->bsd, NULL, s->over);
			sct_line("mach", s, s->mach, NULL, 0);
			sct_line("msg", s, s->msg, s->msg_name, 0);
		}
		memset(s->bsd, 0, sizeof(s->bsd));
		memset(s->mach, 0, sizeof(s->mach));
		memset(s->msg, 0, sizeof(s->msg));
		s->calls = s->over = 0;
		os_atomic_store(&s->thread, 0, release);
	}
}

/* The process named by sctrace=: found again every period, its task pointer published with a reference kept. */
static void
sct_find_target(void)
{
	task_t found = TASK_NULL, t;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		const char *n = task_best_name(t);

		if (n != NULL && strncmp(n, sct_name, SCT_NAME - 1) == 0) {
			task_reference(t);
			found = t;
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	if (found == sct_task) {
		if (found != TASK_NULL) {
			task_deallocate(found);     /* (the reference just taken is not needed: the one kept is still good) */
		}
		return;
	}
	if (sct_task != TASK_NULL) {
		task_deallocate(sct_task);
	}
	sct_task = found;
	os_atomic_store(&sct_target, (uintptr_t)found, relaxed);
}

static void
sct_thread(void *arg __unused, wait_result_t wr __unused)
{
	for (;;) {
		delay_for_interval(SCT_PERIOD_MS, NSEC_PER_MSEC);
		sct_find_target();
		sct_report();
	}
}

/* Called once at boot from cpufreq.c, with the other amp reporters: does nothing unless sctrace= names a process. */
void
hakios_sctrace_start(void)
{
	char buf[SCT_NAME];
	thread_t thread;
	char line[120];

	if (!PE_parse_boot_arg_str("sctrace", buf, sizeof(buf)) || buf[0] == 0) {
		return;
	}
	strlcpy(sct_name, buf, sizeof(sct_name));
	snprintf(line, sizeof(line), "sctrace: counting the syscalls and mach traps of \"%s\" (every 5 s)\n", sct_name);
	sct_say(line);
	hakios_sctrace_on = true;
	if (kernel_thread_start(sct_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
