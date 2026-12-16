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
 * numbers them) with MACH_SEND_MSG counts its destination with the message's msgh_id: the kobject type of the remote
 * port (io_type of a port that is a kernel object), or the name of the task that holds its receive right, or "none"
 * with the caller's name for the port (its low 24 bits) when that name is no send, send-once or receive right of the caller or the port
 * is in no space (in transit, dead), or "recv" when the call only receives or the header cannot be read. The header is
 * the one at the trap's first argument (31, 32: copied in; a bad pointer is only a failed copyin) or, for 47, the one
 * mach_msg2_trap takes from its registers (remote port: low half of the 4th argument; msgh_id: high half of the 5th),
 * as its data argument may be a vector and not a header.
 *
 * Every 5 s, for each thread of the process with more than 200 calls in the window, three lines (the top 12 of each,
 * by count):
 *   sctrace: tid 3545 calls 1234 bsd: 98=900 4=20 ...
 *   sctrace: tid 3545 calls 1234 mach: 31=800 ...
 *   sctrace: tid 3545 calls 1234 msg: kotype 13 id 3405=800 proc backboardd id 1234=12 none 0x1103 id 77=2 recv=3 ...
 * A BSD number is the syscall number, a Mach number the trap table's. "lost" counts the calls of threads that found
 * no free slot (8 threads), "over" those with no free number (64 per table).
 *
 * Locking: none on the counting path. Each slot is written only by the thread that owns it (a syscall runs on one
 * thread); a slot is claimed by a compare-and-swap of its thread pointer. The reporter reads and clears the slots
 * without a lock, so a count made while it clears can be lost, and it can read a half-written number. That is
 * accepted for a diagnostic. The destination lookup is ipc_right_lookup_read (no space lock: the entry table under
 * SMR; it returns the port locked and active, without a reference, as ipc_object_translate uses it), unlocked here.
 * While the port is locked and in a space its receiver space, and so that space's task, cannot be torn down: the
 * name is copied then. The hook takes no other lock; the copyin of a 31/32 header can fault the page in.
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
#include <ipc/ipc_right.h>
#include <mach/message.h>
#include <mach/vm_types.h>
#include <mach/kern_return.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <os/atomic_private.h>
#include <kern/misc_protos.h>   /* copyin() */
#include <string.h>

extern void loader_log_line(const char *line);

#define SCT_PERIOD_MS  5000
#define SCT_HOT        200      /* calls in a window for a thread to be reported */
#define SCT_TOP        12
#define SCT_THREADS    8
#define SCT_NUMS       64       /* distinct numbers (or destinations) per thread and table */
#define SCT_NAME       17       /* MAXCOMLEN + 1 */

/*
 * The keys of the destinations of a mach_msg trap: the kind in bits 60 and up, the msgh_id in bits 24-55, and in the
 * low 24 bits the kobject type, a hash of the receiver's name or the caller's port name.
 */
#define SCT_KIND_KOT   1
#define SCT_KIND_PROC  2
#define SCT_KIND_NONE  3
#define SCT_KIND_RECV  4
#define SCT_KEY(kind, id, low)  (((uint64_t)(kind) << 60) | ((uint64_t)(uint32_t)(id) << 24) | ((uint32_t)(low) & 0xffffffu))
#define SCT_KEY_KIND(key)       ((unsigned)((key) >> 60))
#define SCT_KEY_ID(key)         ((int32_t)(uint32_t)((key) >> 24))
#define SCT_KEY_LOW(key)        ((unsigned)((key) & 0xffffffu))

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
 * The destination of a mach_msg send to the caller's port name remote with msgh_id id. The port comes back locked
 * from ipc_right_lookup_read and is unlocked here; the receiver's name is copied while it is locked.
 */
static void
sct_msg_dest(struct sct_slot *s, mach_port_name_t remote, mach_msg_id_t id)
{
	ipc_entry_bits_t bits = 0;
	ipc_object_t object = IPC_OBJECT_NULL;
	ipc_port_t port;
	ipc_space_t rspace;
	uint64_t key = SCT_KEY(SCT_KIND_NONE, id, remote);
	char name[SCT_NAME] = "";

	if (!MACH_PORT_VALID(remote) ||
	    ipc_right_lookup_read(current_space(), remote, &bits, &object) != KERN_SUCCESS) {
		goto done;
	}
	/* object is locked and active */
	if ((bits & MACH_PORT_TYPE_PORT_RIGHTS) == 0) {
		io_unlock(object);      /* (a port set) */
		goto done;
	}
	port = ip_object_to_port(object);
	if (io_is_kobject(object)) {
		key = SCT_KEY(SCT_KIND_KOT, id, io_type(object));
	} else if (ip_in_a_space(port) && (rspace = port->ip_receiver) != IS_NULL && rspace->is_task != TASK_NULL) {
		const char *n = task_best_name(rspace->is_task);

		strlcpy(name, n != NULL ? n : "?", SCT_NAME);
		key = SCT_KEY(SCT_KIND_PROC, id, sct_hash(name));
	}
	io_unlock(object);
done:
	sct_bump(s->msg, key, name, s->msg_name, &s->over);
}

/* A Mach trap, after its arguments are fetched (mach_syscall): argN is the trap's Nth argument. */
void
hakios_sctrace_mach(thread_t th, unsigned int call, uint64_t arg1, uint64_t arg2, uint64_t arg4, uint64_t arg5)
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
	if (call == 31 || call == 32) {
		/* mach_msg_trap, mach_msg_overwrite_trap: the header at arg1, the option at arg2 */
		mach_msg_user_header_t hdr;     /* (the user's layout: mach_msg_header_t here is the kernel's, with port pointers) */

		if ((arg2 & MACH_SEND_MSG) && copyin((user_addr_t)arg1, &hdr, sizeof(hdr)) == 0) {
			sct_msg_dest(s, hdr.msgh_remote_port, hdr.msgh_id);
		} else {
			sct_bump(s->msg, SCT_KEY(SCT_KIND_RECV, 0, 0), "", s->msg_name, &s->over);
		}
	} else if (call == 47) {
		/* mach_msg2_trap: the options at arg2 (MACH64_SEND_MSG == MACH_SEND_MSG), the header in the registers */
		if (arg2 & MACH64_SEND_MSG) {
			sct_msg_dest(s, (mach_port_name_t)arg4, (mach_msg_id_t)(arg5 >> 32));
		} else {
			sct_bump(s->msg, SCT_KEY(SCT_KIND_RECV, 0, 0), "", s->msg_name, &s->over);
		}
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
		unsigned kind = SCT_KEY_KIND(c->key);
		int w;

		if (names == NULL) {
			w = snprintf(line + used, sizeof(line) - used, " %u=%u", (unsigned)(c->key - 1), c->n);
		} else if (kind == SCT_KIND_PROC) {
			w = snprintf(line + used, sizeof(line) - used, " proc %s id %d=%u", names[top[k]], SCT_KEY_ID(c->key), c->n);
		} else if (kind == SCT_KIND_KOT) {
			w = snprintf(line + used, sizeof(line) - used, " kotype %u id %d=%u", SCT_KEY_LOW(c->key), SCT_KEY_ID(c->key), c->n);
		} else if (kind == SCT_KIND_NONE) {
			w = snprintf(line + used, sizeof(line) - used, " none 0x%x id %d=%u", SCT_KEY_LOW(c->key), SCT_KEY_ID(c->key), c->n);
		} else {
			w = snprintf(line + used, sizeof(line) - used, " recv=%u", c->n);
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
	/* publish the new pointer before the old reference goes, so the hooks never compare with a freed task's address */
	os_atomic_store(&sct_target, (uintptr_t)found, relaxed);
	if (sct_task != TASK_NULL) {
		task_deallocate(sct_task);
	}
	sct_task = found;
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
