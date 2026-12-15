/*
 * Boot-arg amp=1 statistics: how the asymmetric scheduler (the Edge one, with the A76 cores as the
 * P cluster and the A55 cores as the E cluster) placed the work. Every 5 s, to the loader's log and
 * the kernel's:
 *
 *   amp: at MS P NN% E NN% | FG p/e IN p/e DF p/e UT p/e BG p/e   (utilisation of each cluster; the CPU ms
 *                                                                  each scheduling bucket ran on P / on E)
 *   amp: backboardd tid:p/e tid:p/e tid:p/e                        (its three busiest threads: ms on P / on E)
 *   amp: SpringBoard tid:p/e ...
 *
 * What a thread ran is counted when it is switched away from (sched_prim.c: hakios_amp_account), so a
 * thread that never gives up its core shows up late.
 */
#include <kern/recount.h>
#include <kern/kern_types.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <kern/clock.h>
#include <kern/sched.h>
#include <kern/queue.h>
#include <kern/locks.h>
#include <kern/policy_internal.h>
#include <kern/thread_group.h>
#include <kern/sched_clutch.h>
#include <ipc/ipc_importance.h>
#include <mach/task_policy.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <os/atomic_private.h>
#include <kern/misc_protos.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <mach/arm/thread_status.h>
#include <sys/bsdtask_info.h>
#include <string.h>

extern uint32_t hakios_amp_enabled;
extern _Atomic uint64_t hakios_amp_time[2][TH_BUCKET_SCHED_MAX];
extern uint64_t hakios_amp_keep_abs[TH_BUCKET_SCHED_MAX];
extern _Atomic uint64_t hakios_amp_budget_steals[3], hakios_amp_budget_armed, hakios_amp_budget_timers, hakios_amp_budget_idle_timers;
extern uint32_t hakios_amp_ui_spill;
extern uint32_t hk_ui_critical;         /* boot-arg ui_critical (sched_clutch.c), see ui_policy_apply() */
extern _Atomic uint64_t hakios_amp_ui_displace, hakios_amp_ui_spill_n;
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
extern void loader_log_line(const char *line);
extern bool gic_v3_spi_info(unsigned int n, uint32_t *intid, uint64_t *count, uint32_t *aff0);
#define GIC_SPI_REPORT  16
void hakios_amp_start(void);

#define AMP_PERIOD_MS   5000
#define KT_MAX          512             /* kernel threads whose run time is remembered between two lines */
#define KT_TOP          10
#define KT_BT           8
#define AMP_THREADS     64              /* threads of a process remembered between two lines */

static const char *const bucket_name[TH_BUCKET_SCHED_MAX] = {
	[TH_BUCKET_FIXPRI] = "FIX", [TH_BUCKET_SHARE_FG] = "FG", [TH_BUCKET_SHARE_IN] = "IN",
	[TH_BUCKET_SHARE_DF] = "DF", [TH_BUCKET_SHARE_UT] = "UT", [TH_BUCKET_SHARE_BG] = "BG",
};

static void
amp_say(const char *line)
{
	loader_log_line(line);
	printf("%s", line);
}

static uint64_t
to_ms(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000000;
}

static task_t
find_task(const char *name)
{
	task_t found = TASK_NULL, t;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		const char *n = task_best_name(t);

		if (n != NULL && strncmp(n, name, 16) == 0) {
			task_reference(t);
			found = t;
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return found;
}

/*
 * The sampler (boot-arg amp_samp=MS, default 10 (was 2: 500 wakeups a second of the kernel's own); 0: none): every MS it looks at what each processor runs and
 * counts, per process (by its task pointer, resolved to a name only when a line is made), the samples by
 * scheduling bucket on P and on E. The thread it reads is never dereferenced beyond its bucket and task.
 */
#define AMP_TASKS 128
static struct { task_t task; uint16_t n[2][TH_BUCKET_SCHED_MAX]; } samp[AMP_TASKS];
static uint32_t samp_ms = 10;
static uint64_t samp_unit_us;   /* the length of a sample of the last 5 s, in us */

/*
 * Boot-arg amp_ksamp=0 turns this off (default on): what the sampler's "kernel_task" is. In logs/134554-run.log the
 * sampler put kernel_task on the A76 pair for 1.3-2.1 s of every 5 s, during the scripted swipes and at rest after them,
 * while the kernel threads' own run time (the ktop lines, counted at each switch) added up to 60-180 ms: the rest is
 * not a kernel thread that ran. A sample of kernel_task is now split three ways, each by cluster:
 *
 *   amp: ksamp P N (irq I, not running R) E N (irq I, not running R) | tid T 'name' P n E n, ... (the 6 most sampled)
 *
 * irq: the processor was inside an interrupt handler (its cpu_int_state set by the IRQ entry, locore.s) -- time an
 * interrupt took from whatever was running; not running: the processor's state was not PROCESSOR_RUNNING (on its way
 * into or out of idle, or dispatching: the scheduler's own time, charged to the thread it switches away from). And
 * every report, the interrupts each processor took in the 5 s (its cpu_stat.irq_ex_cnt):
 *
 *   amp: irqs cpu0 P N cpu1 P N cpu2 E N ...
 *
 * which says whether the device interrupts (GPU, display, touch, storage) land on the A76s, the cores the window
 * server's frames are made on (gic_v3_spi_attach routes an interrupt to the processor that attaches it). Nothing more
 * than a few loads and counters a sample; the names are found at the report, by thread id, as the ktop lines do.
 */
static uint32_t ksamp_on = 1;
#define KSAMP_TIDS 32
static struct { uint64_t tid; uint32_t n[2]; } ksamp_tid[KSAMP_TIDS];
static uint32_t ksamp_n[2], ksamp_irq[2], ksamp_idle[2], ksamp_lost;
static uint64_t irq_before[MAX_CPUS];

static void
ksamp_note(processor_t pr, thread_t th, unsigned int e)
{
	cpu_data_t *cdp = processor_to_cpu_datap(pr);
	uint64_t tid = th->thread_id;
	unsigned int i;

	ksamp_n[e]++;
	if (cdp != NULL && cdp->cpu_int_state != NULL) {
		ksamp_irq[e]++;
	}
	if (pr->state != PROCESSOR_RUNNING) {
		ksamp_idle[e]++;
	}
	for (i = 0; i < KSAMP_TIDS && ksamp_tid[i].tid != 0 && ksamp_tid[i].tid != tid; i++) {
	}
	if (i == KSAMP_TIDS) {
		ksamp_lost++;
		return;
	}
	ksamp_tid[i].tid = tid;
	ksamp_tid[i].n[e]++;
}

static void
report_ksamp(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	char line[300], names[6][24];
	unsigned int order[6], shown = 0;
	thread_t t;
	int at;

	/* the six most sampled thread ids */
	for (unsigned int r = 0; r < 6; r++) {
		unsigned int best = KSAMP_TIDS;

		for (unsigned int i = 0; i < KSAMP_TIDS && ksamp_tid[i].tid != 0; i++) {
			bool taken = false;

			for (unsigned int k = 0; k < shown; k++) {
				taken |= order[k] == i;
			}
			if (!taken && (best == KSAMP_TIDS || ksamp_tid[i].n[0] + ksamp_tid[i].n[1] > ksamp_tid[best].n[0] + ksamp_tid[best].n[1])) {
				best = i;
			}
		}
		if (best == KSAMP_TIDS) {
			break;
		}
		order[shown] = best;
		names[shown][0] = 0;
		shown++;
	}
	task_lock(kernel_task);
	queue_iterate(&kernel_task->threads, t, thread_t, task_threads) {
		for (unsigned int k = 0; k < shown; k++) {
			if (t->thread_id == ksamp_tid[order[k]].tid && get_bsdthread_info(t) != NULL) {
				char nm[MAXTHREADNAMESIZE];

				bzero(nm, sizeof(nm));
				bsd_getthreadname(get_bsdthread_info(t), nm);
				strlcpy(names[k], nm, sizeof(names[k]));
			}
		}
	}
	task_unlock(kernel_task);
	at = snprintf(line, sizeof(line), "amp: ksamp P %u (irq %u, not running %u) E %u (irq %u, not running %u) |", ksamp_n[0], ksamp_irq[0],
	    ksamp_idle[0], ksamp_n[1], ksamp_irq[1], ksamp_idle[1]);
	for (unsigned int k = 0; k < shown && at < (int)sizeof(line) - 64; k++) {
		at += snprintf(line + at, sizeof(line) - at, " tid %llu '%s' P %u E %u,", (unsigned long long)ksamp_tid[order[k]].tid, names[k],
		    ksamp_tid[order[k]].n[0], ksamp_tid[order[k]].n[1]);
	}
	if (at < (int)sizeof(line) - 24) {
		snprintf(line + at, sizeof(line) - at, " untracked %u\n", ksamp_lost);
	} else {
		snprintf(line + sizeof(line) - 2, 2, "\n");
	}
	amp_say(line);
	bzero(ksamp_tid, sizeof(ksamp_tid));
	ksamp_n[0] = ksamp_n[1] = ksamp_irq[0] = ksamp_irq[1] = ksamp_idle[0] = ksamp_idle[1] = ksamp_lost = 0;

	at = snprintf(line, sizeof(line), "amp: irqs");
	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && at < (int)sizeof(line) - 32; i++) {
		cpu_data_t *cdp = cpu_datap((int)topology->cpus[i].cpu_id);
		uint64_t c;

		if (cdp == NULL) {
			continue;
		}
		c = os_atomic_load(&cdp->cpu_stat.irq_ex_cnt, relaxed);
		at += snprintf(line + at, sizeof(line) - at, " cpu%u %s %llu", topology->cpus[i].cpu_id,
		    topology->cpus[i].cluster_type == CLUSTER_TYPE_P ? "P" : "E", (unsigned long long)(c - irq_before[i]));
		irq_before[i] = c;
	}
	snprintf(line + at, sizeof(line) - at, "\n");
	amp_say(line);

	/* the device interrupts (SPIs) taken by our drivers: GIC id, arrivals in the 5 s, and the Aff0 of the processor each is routed to */
	{
		static uint64_t spi_before[GIC_SPI_REPORT];
		uint32_t id, aff;
		uint64_t cnt;

		at = snprintf(line, sizeof(line), "amp: spis");
		for (unsigned int n = 0; n < GIC_SPI_REPORT && gic_v3_spi_info(n, &id, &cnt, &aff) && at < (int)sizeof(line) - 40; n++) {
			at += snprintf(line + at, sizeof(line) - at, " %u:%llu@cpu%u", id, (unsigned long long)(cnt - spi_before[n]), aff);
			spi_before[n] = cnt;
		}
		snprintf(line + at, sizeof(line) - at, "\n");
		amp_say(line);
	}
}

/*
 * Per-thread FIX time of the user processes, for rt_fix_window() below (amp_fixthr_ms, amp_rt_cap): the sampler counts, per
 * thread id and by cluster, the samples that found a thread of a task other than kernel_task in the FIX bucket. Written by the
 * sampler and read and cleared by the report, both on the amp thread; a thread of the table is only ever found again by its
 * id, under the tasks lock. A task with more FIX threads than the table has places is partly counted (the rest are lost).
 */
#define FIXTHR_MAX 64
static struct { task_t task; uint64_t tid; uint32_t n[2]; } fixthr[FIXTHR_MAX];

static void
fixthr_note(task_t task, thread_t th, unsigned int e)
{
	unsigned int i;

	for (i = 0; i < FIXTHR_MAX && fixthr[i].task != TASK_NULL && fixthr[i].tid != th->thread_id; i++) {
	}
	if (i < FIXTHR_MAX) {
		fixthr[i].task = task;
		fixthr[i].tid = th->thread_id;
		fixthr[i].n[e]++;
	}
}

static void
sample_once(void)
{
	thread_t self = current_thread();

	for (int cpu = 0; cpu <= ml_get_max_cpu_number() && cpu < MAX_CPUS; cpu++) {
		processor_t pr = processor_array[cpu];
		thread_t th;
		struct thread_ro *tro;
		task_t task;
		unsigned int e, b, i;

		if (pr == PROCESSOR_NULL || pr->processor_set == PROCESSOR_SET_NULL) {
			continue;
		}
		th = pr->active_thread;
		if (th == THREAD_NULL || th == self || (th->state & TH_IDLE) || (tro = th->t_tro) == NULL ||
		    (task = tro->tro_task) == TASK_NULL) {
			continue;
		}
		b = th->th_sched_bucket;
		if (b >= TH_BUCKET_SCHED_MAX) {
			continue;
		}
		e = pr->processor_set->pset_type == PSET_AMP_E;
		for (i = 0; i < AMP_TASKS && samp[i].task != task; i++) {
			if (samp[i].task == TASK_NULL) {
				samp[i].task = task;
				break;
			}
		}
		if (i < AMP_TASKS) {
			samp[i].n[e][b]++;
		}
		if (ksamp_on && task == kernel_task) {
			ksamp_note(pr, th, e);
		}
		if (b == TH_BUCKET_FIXPRI && task != kernel_task) {
			fixthr_note(task, th, e);
		}
	}
}


/*
 * kernel_task by thread: every report the kernel threads' P and E run time since the last (the per-thread
 * hk_cluster_time of the scheduler hook), the ten largest:
 *
 *   amp: ktop N 'name' tid T P ms X E ms Y cont C bt a b c d e f     (slide S in the amp: ktopslide line)
 *
 * name: thread_set_thread_name, if the driver gave one; cont: the continuation of a thread blocked with one; bt:
 * the return addresses of a blocked thread's kernel stack (nm the unstripped kernel on the host: addr - slide).
 * A thread that runs at that moment has neither. Switch: boot-arg amp_ktop=0.
 */
static uint32_t ktop_on = 1;
static struct { uint64_t tid, p, e; } kt_prev[KT_MAX];

struct kt_row {
	uint64_t tid, p, e, cont, bt[KT_BT];
	char name[24];
	uint8_t nbt;
	bool running;
};

static void
kt_stack(thread_t t, struct kt_row *r)
{
	vm_offset_t stk = t->kernel_stack;
	const arm_kernel_saved_state_t *ks;
	uint64_t fp;

	if (stk == 0 || t->machine.kstackptr == NULL) {
		return;
	}
	ks = &((thread_kernel_state_t)t->machine.kstackptr)->machine.ss;
	r->bt[r->nbt++] = ks->lr;
	fp = ks->fp;
	while (r->nbt < KT_BT && fp >= stk && fp + 16 <= stk + kernel_stack_size && (fp & 7) == 0) {
		uint64_t ra = ((uint64_t *)fp)[1], next = ((uint64_t *)fp)[0];

		if (ra != 0) {
			r->bt[r->nbt++] = ra;
		}
		if (next <= fp) {
			break;
		}
		fp = next;
	}
}

static void
report_ktop(void)
{
	static struct { uint64_t tid, p, e; } now_t[KT_MAX];
	struct kt_row top[KT_TOP];
	unsigned int ntop = 0, nnow = 0;
	uint64_t tot_p = 0, tot_e = 0;
	thread_t t;
	char line[300];

	bzero(top, sizeof(top));
	task_lock(kernel_task);
	queue_iterate(&kernel_task->threads, t, thread_t, task_threads) {
		uint64_t tid = t->thread_id, p = t->hk_cluster_time[0], e = t->hk_cluster_time[1], dp = p, de = e;
		unsigned int i, at;
		uint64_t ms;
		spl_t s;

		for (i = 0; i < KT_MAX && kt_prev[i].tid != 0; i++) {
			if (kt_prev[i].tid == tid) {
				dp = p - kt_prev[i].p;
				de = e - kt_prev[i].e;
				break;
			}
		}
		if (nnow < KT_MAX) {
			now_t[nnow].tid = tid;
			now_t[nnow].p = p;
			now_t[nnow].e = e;
			nnow++;
		}
		dp = to_ms(dp);
		de = to_ms(de);
		tot_p += dp;
		tot_e += de;
		ms = dp + de;
		if (ms == 0) {
			continue;
		}
		for (at = 0; at < ntop && top[at].p + top[at].e >= ms; at++) {
		}
		if (at >= KT_TOP) {
			continue;
		}
		if (ntop < KT_TOP) {
			ntop++;
		}
		memmove(&top[at + 1], &top[at], (ntop - 1 - at) * sizeof(top[0]));
		bzero(&top[at], sizeof(top[at]));
		top[at].tid = tid;
		top[at].p = dp;
		top[at].e = de;
		s = splsched();
		thread_lock(t);
		top[at].cont = (uintptr_t)t->continuation;
		if ((t->state & (TH_WAIT | TH_RUN)) == TH_WAIT) {
			kt_stack(t, &top[at]);
		} else {
			top[at].running = true;
		}
		thread_unlock(t);
		splx(s);
		if (get_bsdthread_info(t) != NULL) {
			char nm[MAXTHREADNAMESIZE];

			bzero(nm, sizeof(nm));
			bsd_getthreadname(get_bsdthread_info(t), nm);
			strlcpy(top[at].name, nm, sizeof(top[at].name));
		}
	}
	task_unlock(kernel_task);
	bzero(kt_prev, sizeof(kt_prev));
	memcpy(kt_prev, now_t, nnow * sizeof(now_t[0]));
	snprintf(line, sizeof(line), "amp: ktopslide %#lx kernel_task %u threads P ms %llu E ms %llu\n",
	    (unsigned long)vm_kernel_slide, nnow, (unsigned long long)tot_p, (unsigned long long)tot_e);
	amp_say(line);
	for (unsigned int i = 0; i < ntop; i++) {
		int at = snprintf(line, sizeof(line), "amp: ktop %u '%s' tid %llu P ms %llu E ms %llu cont %#llx%s", i, top[i].name,
		    (unsigned long long)top[i].tid, (unsigned long long)top[i].p, (unsigned long long)top[i].e,
		    (unsigned long long)top[i].cont, top[i].running ? " (running)" : " bt");

		for (unsigned int k = 0; k < top[i].nbt; k++) {
			at += snprintf(line + at, sizeof(line) - at, " %#llx", (unsigned long long)top[i].bt[k]);
		}
		snprintf(line + at, sizeof(line) - at, "\n");
		amp_say(line);
	}
}

/*
 * The presenter's run-queue wait: the thread "frames to the panel" (MiniIOMobileFramebuffer.cpp), which puts every frame on the
 * panel, is hard-bound to one A55 and was seen only on E. thread_invoke() (sched_prim.c) calls hakios_amp_wait_note() with the time
 * from the thread's last being made runnable to its running again, when hakios_amp_wait_thread is that thread; one line each 5 s:
 *
 *   amp: presenter tid T cpu C ran N times, runnable wait us avg A max M, over 100 us X, over 500 us Y, over 2 ms Z
 *
 * A high max or Y/Z with the E cores busy means it waits for its core (other E work, an interrupt) and belongs on a P core;
 * all near zero means it does not. Costs three atomic adds in the switch of this one thread. Switch: boot-arg amp_pwait=0.
 */
static uint32_t pwait_on = 1;
thread_t hakios_amp_wait_thread;
static _Atomic uint64_t pw_n, pw_sum, pw_max, pw_100, pw_500, pw_2000;
static _Atomic uint32_t pw_cpu;

void hakios_amp_wait_note(uint64_t ticks);
void
hakios_amp_wait_note(uint64_t ticks)
{
	uint64_t ns, us;

	absolutetime_to_nanoseconds(ticks, &ns);
	us = ns / 1000;
	os_atomic_add(&pw_n, 1, relaxed);
	os_atomic_add(&pw_sum, us, relaxed);
	os_atomic_max(&pw_max, us, relaxed);
	if (us > 100) {
		os_atomic_add(&pw_100, 1, relaxed);
	}
	if (us > 500) {
		os_atomic_add(&pw_500, 1, relaxed);
	}
	if (us > 2000) {
		os_atomic_add(&pw_2000, 1, relaxed);
	}
	os_atomic_store(&pw_cpu, (uint32_t)cpu_number(), relaxed);
}

static void
report_presenter(void)
{
	char line[200];
	uint64_t n, sum, mx, a, b, c;

	if (hakios_amp_wait_thread == THREAD_NULL) {
		thread_t t;

		task_lock(kernel_task);
		queue_iterate(&kernel_task->threads, t, thread_t, task_threads) {
			char nm[MAXTHREADNAMESIZE];

			if (get_bsdthread_info(t) == NULL) {
				continue;
			}
			bzero(nm, sizeof(nm));
			bsd_getthreadname(get_bsdthread_info(t), nm);
			if (strcmp(nm, "frames to the panel") == 0) {
				thread_reference(t);
				hakios_amp_wait_thread = t;
				break;
			}
		}
		task_unlock(kernel_task);
		return;
	}
	n = os_atomic_xchg(&pw_n, 0, relaxed);
	sum = os_atomic_xchg(&pw_sum, 0, relaxed);
	mx = os_atomic_xchg(&pw_max, 0, relaxed);
	a = os_atomic_xchg(&pw_100, 0, relaxed);
	b = os_atomic_xchg(&pw_500, 0, relaxed);
	c = os_atomic_xchg(&pw_2000, 0, relaxed);
	snprintf(line, sizeof(line), "amp: presenter tid %llu cpu %u ran %llu times, runnable wait us avg %llu max %llu, over 100 us %llu, "
	    "over 500 us %llu, over 2 ms %llu\n", (unsigned long long)hakios_amp_wait_thread->thread_id, os_atomic_load(&pw_cpu, relaxed),
	    (unsigned long long)n, (unsigned long long)(n ? sum / n : 0), (unsigned long long)mx, (unsigned long long)a,
	    (unsigned long long)b, (unsigned long long)c);
	amp_say(line);
}

/* is this task still there; if so its name, pid and role (the tasks lock held) */
static bool
task_info_locked(task_t want, char *name, size_t len, int *role)
{
	task_t t;

	queue_iterate(&tasks, t, task_t, tasks) {
		if (t == want) {
			const char *n = task_best_name(t);

			strlcpy(name, n ? n : "?", len);
			*role = proc_get_effective_task_policy(t, TASK_POLICY_ROLE);
			return true;
		}
	}
	return false;
}

static void
report_top(uint64_t window)
{
	char line[300];

	for (int rank = 0; rank < 10; rank++) {
		unsigned int best = AMP_TASKS;
		uint32_t best_p = 0;
		char name[20] = "?";
		int role = -1, at;

		for (unsigned int i = 0; i < AMP_TASKS && samp[i].task != TASK_NULL; i++) {
			uint32_t p = 0;

			for (int b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
				p += samp[i].n[0][b];
			}
			if (p > best_p) {
				best_p = p;
				best = i;
			}
		}
		if (best == AMP_TASKS) {
			break;
		}
		lck_mtx_lock(&tasks_threads_lock);
		if (!task_info_locked(samp[best].task, name, sizeof(name), &role)) {
			strlcpy(name, "(gone)", sizeof(name));
		}
		lck_mtx_unlock(&tasks_threads_lock);
		at = snprintf(line, sizeof(line), "amp: top%d %s role %d P ms", rank, name, role);
		for (int w = 0; w < 2; w++) {
			for (int b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
				at += snprintf(line + at, sizeof(line) - at, "%s%llu", b == 0 ? (w ? " | E ms " : " ") : "/", (unsigned long long)samp[best].n[w][b] * samp_unit_us / 1000);
				samp[best].n[w][b] = 0;
			}
		}
		snprintf(line + at, sizeof(line) - at, " (FIX/FG/IN/DF/UT/BG)\n");
		amp_say(line);
	}
	(void)window;
	bzero(samp, sizeof(samp));
}

/*
 * Boot-arg amp_ui=1 (2): the thread groups of processes that are not "the UI" have their DF (default QoS)
 * work prefer the E pset, so that the P cluster is left to UI work (FIX, FG, IN) when it is saturated. The UI
 * is: kernel_task, backboardd, SpringBoard, and (1) a process whose task role is foreground, control or
 * graphics server; with 2 the names and the foreground role only. A thread group of both is UI.
 * Redone every 500 ms (new processes, a new frontmost app). A group the policy once moved is put back by it.
 */
static uint32_t ui_mode;
#define AMP_TGS 512
#define AMP_TGS_SPARE 128       /* more groups than AMP_TGS: these are put on P whatever they are (a group that cannot be classified is not left at E) */

/*
 * Boot-arg amp_ui_names=a,b,c (default backboardd,SpringBoard): processes that are UI whatever their role (backboardd,
 * the window server, reports role 0 and TASK_GRAPHICS_SERVER is not set for it; nothing else tells it from a daemon:
 * its FIX threads belong to other tasks' work as well). Compared by name only in the 500 ms look, never at a wake.
 */
static char ui_names[64] = "backboardd,SpringBoard";

static bool
name_in_list(const char *list, const char *n, bool prefix_ok)
{
	size_t nl = n ? strlen(n) : 0;

	for (const char *p = list; nl && *p;) {
		const char *e = p;

		while (*e && *e != ',') {
			e++;
		}
		/* (prefix_ok: a process name is cut at 15-16 characters, "iconservicesagent" is "iconservicesage") */
		if (((size_t)(e - p) == nl || (prefix_ok && nl >= 15 && (size_t)(e - p) > nl)) && strncmp(n, p, nl) == 0) {
			return true;
		}
		p = *e ? e + 1 : e;
	}
	return false;
}

static bool
ui_name_match(const char *n)
{
	return name_in_list(ui_names, n, false);
}

/*
 * With amp_ui_spill=1: a task that holds an importance boost (a receiver with a live assertion: a UI process or
 * another sent it a message and waits) is UI while it holds it: MTLCompilerService compiling for backboardd. The
 * donor is not known, so a boost from a daemon counts too.
 */
static bool
task_boosted_receiver(task_t t)
{
	ipc_importance_task_t imp = t->task_imp_base;

	return imp != IIT_NULL && imp->iit_receiver && imp->iit_assertcnt > 0;
}

static bool
task_is_ui(task_t t)
{
	const char *n = task_best_name(t);
	int role = proc_get_effective_task_policy(t, TASK_POLICY_ROLE);

	if (t == kernel_task || ui_name_match(n)) {
		return true;
	}
	if (role == TASK_FOREGROUND_APPLICATION || (hakios_amp_ui_spill && task_boosted_receiver(t))) {
		return true;
	}
	return ui_mode == 1 && (role == TASK_CONTROL_APPLICATION || role == TASK_GRAPHICS_SERVER);
}

/*
 * Boot-arg amp_look=0 turns this off (default on): the look at every thread group, every 500 ms, runs without amp_ui=
 * as well. Before, it ran only with amp_ui=1|2 (or amp_ui_spill=1), and none of the runs since 2026-12-11 had those:
 * every "amp: at" line of logs/134554-run.log says ui=0. So the marking ui_critical=1 (the default) is meant to do --
 * backboardd's and SpringBoard's groups flagged CRITICAL, which sched_clutch.c's floor keeps ahead of other groups of
 * their QoS -- never happened; what ui_critical's screening (57.0 vs 55.0 fps) measured was its other, global parts.
 * With the look on and amp_ui=0 the groups' placement is left alone unless amp_lesser= (below) says otherwise.
 * Cost: a walk of the tasks and their threads, under the tasks lock, twice a second, on this thread.
 */
static uint32_t look_on = 1;

/*
 * Boot-arg amp_lesser=0 turns this off (default on; it acts with the look, amp_look=1, when amp_ui=0): every thread group
 * has its utility and background work (the UT and BG buckets) preferred on the E cluster, the A55s, and everything else on
 * P -- what sched_clutch.c gives a group made after the clusters were set up (sched_edge_default_preferred_pset). A
 * group made before that, in early boot while there was one pset (the default and kernel groups, the ones the daemons
 * without a group of their own share), kept the boot pset for all of its buckets, BG included, and nothing ever set it
 * again (no CLPC on this port). logs/134554-run.log, the scripted swipes: BG work ran 2.0-2.5 s of every 5 s on the
 * A76 pair while the A55s were 10-19% busy, and at rest after the bench 3.8-4.0 s of every 5 s on P with E at 0-1%.
 * The clutch picks a BG thread over an FG one once FG's warp is spent, so that was time SpringBoard's main thread and
 * backboardd's other threads could wait behind. FIX, FG, IN and DF keep P (DF too: amp_ui=1, which moved non-UI DF
 * to E, lost in November); a running thread is not moved (no MIGRATE option), only where it is placed next. A group
 * whose preference already matches costs nothing (sched_edge_tg_preferred_pset_change returns at once).
 */
static uint32_t lesser_on = 1;
static uint32_t lesser_moved;   /* thread groups whose UT or BG preference amp_lesser changed, since boot (each one also logged) */

/*
 * Boot-arg amp_spin=0 turns this off (default on; it acts with amp_lesser, amp_look=1, amp_ui=0 or not): a thread that
 * spins in a yield loop -- found depressed (TH_SFLAG_DEPRESS or POLLDEPRESS: thread_switch(SWITCH_OPTION_DEPRESS),
 * swtch_pri(), what libdispatch's and libplatform's wait-for-another-thread loops call) at two looks in a row, 500 ms
 * apart, which a single short yield never is -- is soft-bound to the E cluster (th_bound_pset_id, the pset binding
 * the kernel's own sysctl uses) until it has been neither seen depressed nor busy (SPIN_KEEP_PART) at SPIN_RELEASE looks in a row (2 s), then let go.
 * Why amp_lesser alone did nothing for "BG on P" (logs/142226-run.log with it, 142825-run.log with amp_look=0
 * amp_lesser=0: the same 3.9-4.2 s of BG on P per 5 s at rest, E at 0%, while UT went to E in both): that BG was one
 * locationd thread spinning, 0.8 s IN + 4.2 s BG of one A76 every 5 s. A depressed thread runs at priority 0, so
 * sched_clutch_update_thread_bucket() files it under BG (its sched_pri: the hakios_amp_time counters and the sampler
 * say BG), but sched_edge_thread_preferred_pset() deliberately takes the bucket of its base priority while it is
 * depressed -- IN here, which prefers P and which amp_keep= keeps there -- so the group's BG preference never applies
 * to it, an idle E core may not steal it (amp_keep) and nothing rebalances it: it is native where it is. It never
 * blocks, so it sat on an A76 for the whole session, the A76 pair 51% busy with the phone at rest.
 * Placement only, nothing else of the thread changes; the threads of a UI task (task_is_ui(): kernel_task, the
 * amp_ui_names, the foreground app) and threads that are not timeshare, bound to a processor or already bound to a
 * pset (by themselves, through the sysctl) are never touched. Once bound, the thread leaves P at its next preemption
 * (the 100 Hz kernel pollers give one every few ms; a yield alone does not consult thread_avoid_processor()).
 */
static uint32_t spin_on = 1;
#define SPIN_MAX        16
#define SPIN_RELEASE    4
static struct { thread_t th; uint32_t misses; bool fresh; uint64_t run, at; } spin_bound[SPIN_MAX];
/*
 * (A bound thread is kept while it is seen depressed OR used at least 1/SPIN_KEEP_PART of a core since the last look:
 * the depressed flag is only up for the instant of each yield, so a thread still spinning on an A55 is often caught
 * between yields; with the flag alone, logs/144237-run.log let the same locationd thread go and bound it again ten
 * times, back on an A76 most of the time. The run time is recount_thread_time_mach(), the thread's own counters.)
 */
#define SPIN_KEEP_PART  10
static uint64_t spin_prev[SPIN_MAX], spin_now[SPIN_MAX];       /* thread ids seen depressed at the last look, at this one */
static unsigned int spin_prev_n, spin_now_n;
static uint32_t spin_bound_n, spin_bound_total;

static uint32_t ui_tgs_seen, ui_tgs_dropped;    /* thread groups of the last look, and those beyond the table (AMP_TGS + AMP_TGS_SPARE) */
static uint32_t ui_demoted;     /* thread groups with their DF at E at the last look */
static uint32_t ui_marked;      /* thread groups flagged ui_critical, since boot */

/*
 * A thread of the walk (its task locked, the thread not): with amp_spin, note it if it is
 * depressed and may be bound, refresh it if it is one of ours; a thread seen depressed at the previous look too is
 * returned, referenced, to be bound once the locks are dropped.
 */
static thread_t
spin_note(thread_t th, uint64_t tid, bool depressed, bool movable)
{
	unsigned int i;

	for (i = 0; i < SPIN_MAX; i++) {
		if (spin_bound[i].th == th) {
			spin_bound[i].fresh |= depressed;
			return THREAD_NULL;
		}
	}
	if (!depressed || !movable) {
		return THREAD_NULL;
	}
	if (spin_now_n < SPIN_MAX) {
		spin_now[spin_now_n++] = tid;
	}
	for (i = 0; i < spin_prev_n; i++) {
		if (spin_prev[i] == tid) {
			thread_reference(th);
			return th;
		}
	}
	return THREAD_NULL;
}

/* After the walk, no lock held: the threads of spin_note() bound to E, ours that stopped spinning (or ended) let go */
static void
spin_update(pset_id_t e_pset, thread_t *bind, unsigned int nbind)
{
	for (unsigned int i = 0; i < SPIN_MAX; i++) {
		thread_t th = spin_bound[i].th;

		if (th == THREAD_NULL) {
			continue;
		}
		{
			uint64_t run = th->active ? recount_thread_time_mach(th) : spin_bound[i].run, at = mach_absolute_time();
			bool busy = (run - spin_bound[i].run) * SPIN_KEEP_PART >= at - spin_bound[i].at;

			spin_bound[i].run = run;
			spin_bound[i].at = at;
			spin_bound[i].misses = (spin_bound[i].fresh || busy) ? 0 : spin_bound[i].misses + 1;
		}
		spin_bound[i].fresh = false;
		if (spin_bound[i].misses >= SPIN_RELEASE || !th->active) {
			if (th->active && th->th_bound_pset_id == e_pset) {
				(void)thread_soft_bind_pset_id(th, THREAD_BOUND_PSET_NONE, THREAD_UNBIND);
			}
			thread_deallocate(th);
			spin_bound[i].th = THREAD_NULL;
			spin_bound_n--;
		}
	}
	for (unsigned int k = 0; k < nbind; k++) {
		thread_t th = bind[k];
		unsigned int i;

		for (i = 0; i < SPIN_MAX && spin_bound[i].th != THREAD_NULL; i++) {
		}
		/* (unbound still: the thread may have bound itself since the walk) */
		if (i == SPIN_MAX || th->th_bound_pset_id != THREAD_BOUND_PSET_NONE ||
		    thread_soft_bind_pset_id(th, e_pset, 0) != KERN_SUCCESS) {
			thread_deallocate(th);
			continue;
		}
		spin_bound[i].th = th;
		spin_bound[i].misses = 0;
		spin_bound[i].fresh = false;
		spin_bound[i].run = recount_thread_time_mach(th);
		spin_bound[i].at = mach_absolute_time();
		spin_bound_n++;
		spin_bound_total++;
		if (spin_bound_total <= 8) {
			char line[120];
			task_t task = get_threadtask(th);

			snprintf(line, sizeof(line), "amp: spin: thread %llu of %s, depressed at two looks in a row, bound to E (%u so far)\n",
			    (unsigned long long)th->thread_id, task != TASK_NULL ? task_best_name(task) : "?", spin_bound_total);
			amp_say(line);
		}
	}
	memcpy(spin_prev, spin_now, sizeof(spin_prev));
	spin_prev_n = spin_now_n;
	spin_now_n = 0;
}

/*
 * Boot-arg amp_icons_e=1 (default 1; 0 off; davinci 2026-12-14: 1% low 12.7 vs 12.9 and 9.0 vs 9.2 against controls of the same bench mode, so no loss, and P time freed; needs the look, amp_look=1, and amp_lesser=1): while a critical UI process (the
 * amp_ui_names: backboardd, SpringBoard) is busy -- its threads used at least 1/ICON_BUSY_PART of a core over the last look --
 * the threads of the processes named by amp_lesser_names (default iconservicesagent; a,b,c, matched like amp_ui_names but a
 * name cut at 15-16 characters by the kernel matches too, e.g. iconservicesagent,chronod) are soft-bound to the E cluster
 * (thread_soft_bind_pset_id, as amp_spin does): they run on the A55s only, never on an A76 the UI could use. Let go when the
 * UI has been idle for ICON_IDLE_LOOKS looks in a row (1 s), so icon rendering at rest keeps all cores. Only timeshare threads
 * that are not bound to a processor or pset, and not of a UI task, are touched; placement only, nothing else changes.
 * amp_icons_e=2: the same, but without the wait for the UI to be seen busy: the lesser tasks are bound to E from the first
 * look and never let go. An A/B candidate only, not shown to cure a hitch: the agent runs on the A76s while the UI is idle
 * (logs/135327-run.log:45049, P ms 2233 in the window that ends 0.15 s after step 4's 200 ms frame), but that window's 2 busy
 * looks put the binding at uptime 124.78 at the latest, before the frame began (124.93; amp and ui_bench clocks 24.42-24.47 s
 * apart, from the order of their lines), and step 5's 143 ms frame (126.17-126.32) falls in the next window, P ms 0
 * (45250). 121924 and 121038 likewise: bound 0.5 s before their step 4 frames. Off by default: icon rendering at rest then
 * runs on the A55s only, and the agent's post-boot work (113-153 s of processor time each boot, uptime ~66-176) takes longer.
 * Every 5 s a line says how much of the lesser tasks' time ran on E and on P (the sampler's counts, ms):
 *
 *   amp: icons: iconservicesagent P ms x E ms y (sampled) | UI busy looks b/n bound now/total
 */
static uint32_t icons_e = 1;
static char lesser_names[64] = "iconservicesagent";
#define ICON_MAX        16
#define ICON_BUSY_PART  10
#define ICON_IDLE_LOOKS 2
static thread_t icon_bound[ICON_MAX];
static uint32_t icon_bound_n, icon_bound_total, icon_looks, icon_busy_looks;
static uint32_t icon_idle = ICON_IDLE_LOOKS;    /* (idle until a look has seen the UI busy: nothing bound at the first look) */
static bool icon_ui_busy;
static uint64_t icon_ui_prev, icon_ui_at;

static bool
icon_bound_has(thread_t th)
{
	for (unsigned int i = 0; i < ICON_MAX; i++) {
		if (icon_bound[i] == th) {
			return true;
		}
	}
	return false;
}

/* After the walk, no lock held: decide busy from the UI threads' run time, then bind the candidates or let go of the bound */
static void
icon_update(pset_id_t e_pset, uint64_t ui_run, thread_t *cand, unsigned int ncand)
{
	uint64_t at = mach_absolute_time();
	bool busy = false;

	if (icon_ui_at != 0 && ui_run >= icon_ui_prev) {
		busy = (ui_run - icon_ui_prev) * ICON_BUSY_PART >= at - icon_ui_at;
	}
	icon_ui_prev = ui_run;
	icon_ui_at = at;
	icon_looks++;
	icon_busy_looks += busy;
	icon_idle = busy ? 0 : icon_idle + 1;
	icon_ui_busy = icons_e >= 2 || busy || icon_idle < ICON_IDLE_LOOKS;

	for (unsigned int i = 0; i < ICON_MAX; i++) {
		thread_t th = icon_bound[i];

		if (th == THREAD_NULL) {
			continue;
		}
		if (!icon_ui_busy || !th->active) {
			if (th->active && th->th_bound_pset_id == e_pset) {
				(void)thread_soft_bind_pset_id(th, THREAD_BOUND_PSET_NONE, THREAD_UNBIND);
			}
			thread_deallocate(th);
			icon_bound[i] = THREAD_NULL;
			icon_bound_n--;
		}
	}
	for (unsigned int k = 0; k < ncand; k++) {
		thread_t th = cand[k];
		unsigned int i;

		for (i = 0; i < ICON_MAX && icon_bound[i] != THREAD_NULL; i++) {
		}
		if (!icon_ui_busy || i == ICON_MAX || th->th_bound_pset_id != THREAD_BOUND_PSET_NONE ||
		    thread_soft_bind_pset_id(th, e_pset, 0) != KERN_SUCCESS) {
			thread_deallocate(th);
			continue;
		}
		icon_bound[i] = th;
		icon_bound_n++;
		icon_bound_total++;
	}
}

/* Every 5 s, from the amp thread before report_top() clears the samples */
static void
report_icons(void)
{
	char line[200], name[20] = "";
	uint64_t p = 0, e = 0;
	bool found = false;
	task_t t;

	if (!icons_e) {
		return;
	}
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		const char *n = task_best_name(t);

		if (t == kernel_task || !name_in_list(lesser_names, n, true)) {
			continue;
		}
		if (!found) {
			strlcpy(name, n, sizeof(name));
			found = true;
		}
		for (unsigned int i = 0; i < AMP_TASKS && samp[i].task != TASK_NULL; i++) {
			if (samp[i].task == t) {
				for (int b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
					p += samp[i].n[0][b];
					e += samp[i].n[1][b];
				}
			}
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	snprintf(line, sizeof(line), "amp: icons: %s P ms %llu E ms %llu (sampled) | UI busy looks %u/%u bound %u/%u\n", found ? name : "(no such task)",
	    p * samp_unit_us / 1000, e * samp_unit_us / 1000, icon_busy_looks, icon_looks, icon_bound_n, icon_bound_total);
	icon_looks = icon_busy_looks = 0;
	amp_say(line);
}

static void
ui_policy_apply(void)
{
	static struct { struct thread_group *tg; bool ui; bool named; } tgs[AMP_TGS + AMP_TGS_SPARE];
	thread_t spin_bind[SPIN_MAX], icon_cand[ICON_MAX];
	unsigned int dropped = 0, nbind = 0, ncand = 0;
	uint64_t icon_ui_run = 0;
	bool icons = icons_e && lesser_on;
	unsigned int n = 0;
	pset_id_t e_pset = PSET_ID_INVALID, p_pset = PSET_ID_INVALID;
	bool spin = spin_on && lesser_on;
	task_t t;

	for (pset_id_t id = 0; id < sched_num_psets; id++) {
		if (pset_array[id] != PROCESSOR_SET_NULL) {
			if (pset_array[id]->pset_type == PSET_AMP_E && e_pset == PSET_ID_INVALID) {
				e_pset = id;
			} else if (pset_array[id]->pset_type == PSET_AMP_P && p_pset == PSET_ID_INVALID) {
				p_pset = id;
			}
		}
	}
	if (e_pset == PSET_ID_INVALID || p_pset == PSET_ID_INVALID) {
		return;
	}
	bzero(tgs, sizeof(tgs));
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, t, task_t, tasks) {
		bool ui = task_is_ui(t);
		/* by name only (backboardd, SpringBoard, the other amp_ui_names), not the foreground app or a boosted receiver: those are UI for placement, not "critical" */
		bool named = hk_ui_critical && ui_name_match(task_best_name(t));
		thread_t th;
		/* amp_icons_e: the critical UI's run time, and the lesser tasks' threads (not of a UI task) */
		bool icon_ui = icons && ui_name_match(task_best_name(t));
		bool icon_less = icons && !ui && name_in_list(lesser_names, task_best_name(t), true);

		task_lock(t);
		queue_iterate(&t->threads, th, thread_t, task_threads) {
			struct thread_group *tg;
			unsigned int i;
			bool depressed, movable;
			spl_t s = splsched();

			/* The thread's group changes under the thread lock, and the thread holds no reference of its own */
			thread_lock(th);
			tg = thread_group_get(th);
			if (tg != NULL) {
				thread_group_retain(tg);
			}
			/* (amp_spin: a yield loop's thread, see spin_on) */
			depressed = (th->sched_flags & TH_SFLAG_DEPRESSED_MASK) != 0;
			movable = !ui && th->sched_mode == TH_MODE_TIMESHARE && th->bound_processor == PROCESSOR_NULL &&
			    th->th_bound_pset_id == THREAD_BOUND_PSET_NONE;
			thread_unlock(th);
			splx(s);
			if (icon_ui) {
				icon_ui_run += recount_thread_time_mach(th);
			}
			if (icon_less && movable && ncand < ICON_MAX && !icon_bound_has(th)) {
				thread_reference(th);
				icon_cand[ncand++] = th;
			}
			if (spin) {
				thread_t b = spin_note(th, th->thread_id, depressed, movable);

				if (b != THREAD_NULL && nbind < SPIN_MAX) {
					spin_bind[nbind++] = b;
				} else if (b != THREAD_NULL) {
					thread_deallocate_safe(b);
				}
			}
			if (tg == NULL) {
				continue;
			}
			for (i = 0; i < n && tgs[i].tg != tg; i++) {
			}
			if (i < n) {
				thread_group_release(tg);       /* (already held from an earlier thread) */
			} else if (n >= AMP_TGS + AMP_TGS_SPARE) {
				dropped++;
				thread_group_release(tg);
				continue;
			} else {
				tgs[n].tg = tg;
				tgs[n].ui = false;
				tgs[n].named = false;
				n++;
			}
			tgs[i].ui |= ui || i >= AMP_TGS;
			tgs[i].named |= named && i < AMP_TGS;
		}
		task_unlock(t);
	}
	lck_mtx_unlock(&tasks_threads_lock);

	ui_demoted = 0;
	ui_tgs_seen = n;
	ui_tgs_dropped = dropped;
	for (unsigned int i = 0; i < n; i++) {
		pset_id_t want[TH_BUCKET_SCHED_MAX];

		for (int b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
			if (ui_mode) {
				want[b] = (b == TH_BUCKET_SHARE_UT || b == TH_BUCKET_SHARE_BG || (b == TH_BUCKET_SHARE_DF && !tgs[i].ui) ||
				    (hakios_amp_ui_spill && !tgs[i].ui && (b == TH_BUCKET_SHARE_FG || b == TH_BUCKET_SHARE_IN))) ? e_pset : p_pset;
			} else {
				/* (amp_look without amp_ui: amp_lesser's placement, the stock default of a group made after the clusters) */
				want[b] = (b == TH_BUCKET_SHARE_UT || b == TH_BUCKET_SHARE_BG) ? e_pset : p_pset;
			}
		}
		ui_demoted += ui_mode && !tgs[i].ui;
		/*
		 * Boot-arg ui_critical=1 (default; 0 off): the groups of the processes named by amp_ui_names (backboardd, the
		 * window server's work-interval groups its threads have joined, SpringBoard) are flagged CRITICAL and
		 * STRICT_TIMERS, and sched_clutch.c's interactivity floor then keeps them ahead of other groups of their QoS.
		 * Done here, with no task or tasks_threads lock held (the flags lock is taken), once the group is seen on the
		 * look: a group made after it (a new work interval) is flagged at the next one, at most 500 ms (250 with
		 * amp_ui_spill) later. A group that is shared with another process is flagged with it, as it is UI for the
		 * placement above. Reading the flags first: a group already flagged costs no lock.
		 */
		if (tgs[i].named && (thread_group_get_flags(tgs[i].tg) & THREAD_GROUP_FLAGS_STRICT_TIMERS) == 0) {
			thread_group_mark_ui_critical(tgs[i].tg);
			ui_marked++;
		}
		/* With amp_ui_spill the threads of a group moved to E that run on P now are told to go (the stock option: an AST or IPI each), not left to look "foreign" until they block */
		if (ui_mode || lesser_on) {
			if (!ui_mode) {
				/* amp_lesser: what it changes is said, once a group (only the groups made before the clusters should be) */
				sched_clutch_t c = sched_clutch_for_thread_group(tgs[i].tg);
				pset_id_t ut = os_atomic_load(&c->sc_clutch_groups[TH_BUCKET_SHARE_UT].scbg_preferred_pset, relaxed);
				pset_id_t bg = os_atomic_load(&c->sc_clutch_groups[TH_BUCKET_SHARE_BG].scbg_preferred_pset, relaxed);

				if (ut != e_pset || bg != e_pset) {
					char line[140];
					const char *name = thread_group_get_name(tgs[i].tg);

					if (++lesser_moved <= 16) {
						snprintf(line, sizeof(line), "amp: lesser: thread group %llu '%s': UT and BG preferred on E (were pset %u and %u; %u groups so far)\n",
						    (unsigned long long)thread_group_get_id(tgs[i].tg), name != NULL ? name : "", ut, bg, lesser_moved);
						amp_say(line);
					}
				}
			}
			sched_edge_tg_preferred_pset_change(tgs[i].tg, want, hakios_amp_ui_spill ? SCHED_PERFCONTROL_PREFERRED_PSET_MIGRATE_RUNNING : 0);
		}
		thread_group_release(tgs[i].tg);
	}
	if (spin) {
		spin_update(e_pset, spin_bind, nbind);
	}
	if (icons || icon_bound_n) {
		icon_update(e_pset, icon_ui_run, icon_cand, ncand);
	}
}

/*
 * Boot-arg amp_fixthr_ms=N (default 1000; 0 off): when a task that is not UI (task_is_ui(): kernel_task, the amp_ui_names, the
 * foreground app) ran more than N ms in the FIX bucket in the 5 s (P and E together), a line for each of its (at most 4) busiest
 * FIX threads, from the sampler's per-thread counts (a thread's ms is its samples times the sample length):
 *
 *   amp: fixthr audiomxd[65] tid 1234 'name' pri 97 base 97 mode 2 P ms 1500 E ms 20 bound E|-
 *
 * (pri: the scheduled priority now; mode: TH_MODE_REALTIME 1, FIXED 2, TIMESHARE 3; the name is pthread_setname_np's, empty
 * if the thread has none -- a dispatch worker has none, a thread of a CoreAudio IO or a CoreMedia server queue often does.)
 * Why: audiomxd burned 1.3-2.7 s of FIX on the A76 pair per 5 s (logs/142825, 145752, 153014) and the process totals of "amp: top"
 * do not say which of its threads.
 *
 * Boot-arg amp_rt_cap=0 turns the safety net off (default on), amp_rt_cap_pct=N (default 20) is its limit: a task that is not
 * UI whose FIX threads ran more than N percent of one A76 (so N*50 ms of the 5 s) on P in the 5 s has the threads that ran 100 ms
 * or more of it soft-bound to the E cluster (thread_soft_bind_pset_id, as amp_spin does; the busiest 8 threads in all), and
 *
 *   amp: rt_cap: audiomxd[65] FIX P 1500 ms E 20 ms in 5 s (limit 1000): thread(s) 1234 5678 bound to E
 *
 * is said, once for each task and look. A bound thread is let go when its FIX time (P and E) has been under half the limit in
 * two reports running ("amp: rt_cap: released thread 1234 of audiomxd"), when it ends, or at once when its task has become UI
 * (" (UI now)"). Bounded: CAP_LINES rt_cap lines (binds and releases) and FIXTHR_LINES fixthr lines a boot. No lock is held in the binding and the
 * releasing: the threads are referenced under the task's lock, as amp_spin's are, and bound only if nothing else has bound them.
 * Why 20 and not more: the burn that this is for is 1.3-2.7 s of the 5 s (26-54% of a core), no other process that is not UI
 * has ever shown more than 110 ms of FIX in these logs (134554, 144237, 145752), and a bound thread only runs on an A55 instead.
 * Real-time threads (sched_mode TH_MODE_REALTIME, or demoted from it for now: saved_mode) are never bound: audiomxd's HAL I/O
 * threads are real-time, and on an A55 they missed their deadlines (a speaker glitch, logs/223150-run.log:4480). The walk reads
 * the mode under the thread's lock and leaves such a thread alone; the line then ends "; N real-time thread(s) left alone" (after
 * "bound to E" if others were bound, or after "no thread to bind ...").
 * WHEN AUDIO PLAYS (a sink on davinci): the cap must leave the real I/O threads alone, or a speaker's real-time I/O thread
 * (about 20% of a core with Darwin's chains, logs/235754) would be moved to an A55 and glitch. Skip a task's threads while the
 * HAL's plug-in reports I/O running (its "hakios: audio: ... I/O starts" lines; there is no kernel flag for it yet: it would
 * be one set by /dev/hakios-audio's open or by the plug-in), or raise amp_rt_cap_pct above the I/O's share. Today no audio plays
 * on this board, so a capped audiomxd cannot glitch anything.
 */
static uint32_t fixthr_ms = 1000;
static uint32_t rt_cap_on = 1;
static uint32_t rt_cap_pct = 20;
#define CAP_MAX         8
#define CAP_RELEASE     2
#define CAP_REPS        12
#define CAP_LINES       64      /* the "amp: rt_cap:" lines, binds and releases together, said in all since boot */
static struct { thread_t th; uint32_t calm; } cap_bound[CAP_MAX];
static uint32_t cap_lines;
#define FIXTHR_LINES    240     /* the "amp: fixthr" lines said in all since boot (a long burn: 4 a task every 5 s) */
static uint32_t fixthr_lines;

static bool
find_psets(pset_id_t *e_pset, pset_id_t *p_pset)
{
	*e_pset = *p_pset = PSET_ID_INVALID;
	for (pset_id_t id = 0; id < sched_num_psets; id++) {
		if (pset_array[id] != PROCESSOR_SET_NULL) {
			if (pset_array[id]->pset_type == PSET_AMP_E && *e_pset == PSET_ID_INVALID) {
				*e_pset = id;
			} else if (pset_array[id]->pset_type == PSET_AMP_P && *p_pset == PSET_ID_INVALID) {
				*p_pset = id;
			}
		}
	}
	return *e_pset != PSET_ID_INVALID && *p_pset != PSET_ID_INVALID;
}

/*
 * Our own driver threads that are not on the input -> render -> present path go to the E cluster (the A55 cores): they poll or
 * wake a thousand times a second (the audio DSP's link thread sleeps 1 ms in a loop, the sensor and modem links likewise) and
 * kernel threads run above every user thread, so on an A76 each wake took the core from the window server and kept it out of
 * idle. logs/024832-run.log (ui_bench=2), by the ktop lines: kernel_task 25.5 s on P in 240 s, of which the adsp link thread 5.5 s,
 * the sound feeder 3.8, fastrpc 1.7, mpss 1.2 and the rest of the 1 ms pollers; and the interrupts of the A76 pair 15-30 thousand
 * a 5 s against 0.5-5 thousand on each A55. The thread calls itself (first thing in its function):
 *
 *   hakios_thread_prefer_e(HK_E_xxx, "what");     -> "amp: ebind: 'what' tid T soft-bound to the E cluster"
 *
 * A soft bind to the E pset (as amp_rt_cap and amp_spin do): the thread runs on any A55, never on an A76 while it is bound.
 * Does nothing without an E cluster (no amp=1). Boot-arg ebind=MASK: a bit per group of board.h (HK_E_*), default 15 (the ADSP, the
 * modem, Wi-Fi and the pollers: battery, thermal, haptic, IMU); 16 (the audio feeder: audio is not UI but a
 * late period is heard) is opt-in; ebind=0 leaves every thread where the scheduler put it.
 */
static uint32_t ebind_mask = 15;
static bool ebind_parsed;
static _Atomic uint32_t ebind_lines;
#define EBIND_PENDING 24
static _Atomic(thread_t) ebind_pending[EBIND_PENDING];   /* threads that asked before an A55 was up, bound by ebind_flush() (the amp thread) */

/* is a processor of the pset up (running or idle): a thread bound to a pset with none would wait for one */
static bool
pset_has_cpu_up(pset_id_t id)
{
	for (int cpu = 0; cpu <= ml_get_max_cpu_number() && cpu < MAX_CPUS; cpu++) {
		processor_t pr = processor_array[cpu];

		if (pr != PROCESSOR_NULL && pr->processor_set == pset_array[id] &&
		    (pr->state == PROCESSOR_RUNNING || pr->state == PROCESSOR_IDLE)) {
			return true;
		}
	}
	return false;
}

static void
ebind_say(thread_t th, const char *what)
{
	char line[120];

	if (os_atomic_inc_orig(&ebind_lines, relaxed) < 48) {
		snprintf(line, sizeof(line), "amp: ebind: '%s' tid %llu soft-bound to the E cluster\n", what, (unsigned long long)th->thread_id);
		amp_say(line);
	}
}

void hakios_thread_prefer_e(unsigned int group, const char *what);
void
hakios_thread_prefer_e(unsigned int group, const char *what)
{
	pset_id_t e_pset, p_pset;
	thread_t self = current_thread();

	if (!ebind_parsed) {
		PE_parse_boot_argn("ebind", &ebind_mask, sizeof(ebind_mask));
		ebind_parsed = true;
	}
	if ((ebind_mask & group) == 0 || !find_psets(&e_pset, &p_pset) || self->th_bound_pset_id != THREAD_BOUND_PSET_NONE ||
	    self->bound_processor != PROCESSOR_NULL) {
		return;
	}
	if (!pset_has_cpu_up(e_pset)) {
		/* (early in the boot: the A55 cores come up after the first drivers' threads) the amp thread binds it when one is */
		thread_reference(self);
		for (unsigned int i = 0; i < EBIND_PENDING; i++) {
			thread_t none = THREAD_NULL;

			if (os_atomic_cmpxchg(&ebind_pending[i], none, self, relaxed)) {
				return;
			}
		}
		thread_deallocate(self);
		return;
	}
	if (thread_soft_bind_pset_id(self, e_pset, 0) == KERN_SUCCESS) {
		ebind_say(self, what);
	}
}

/*
 * The A55 that device interrupts of no concern to the picture (the Wi-Fi radio's) are routed to (gic_v3_spi_route_cpu(); the
 * driver asks after attaching): the last A55 that is up, never CPU 2, where the presenter is bound. -1: none. Boot-arg
 * irq_e=0 leaves the Wi-Fi radio's interrupts on the processor that attached them (default on).
 * An SPI otherwise goes to the processor that attached it, which is an A76 when the attaching thread ran there.
 */
int hakios_amp_irq_cpu(void);
int
hakios_amp_irq_cpu(void)
{
	static uint32_t irq_e = 1;
	static bool parsed;
	pset_id_t e_pset, p_pset;

	if (!parsed) {
		PE_parse_boot_argn("irq_e", &irq_e, sizeof(irq_e));
		parsed = true;
	}
	if (irq_e == 0 || !find_psets(&e_pset, &p_pset)) {
		return -1;
	}
	for (int cpu = ml_get_max_cpu_number() < MAX_CPUS ? ml_get_max_cpu_number() : MAX_CPUS - 1; cpu >= 3; cpu--) {
		processor_t pr = processor_array[cpu];

		if (pr != PROCESSOR_NULL && pr->processor_set == pset_array[e_pset] &&
		    (pr->state == PROCESSOR_RUNNING || pr->state == PROCESSOR_IDLE)) {
			return cpu;
		}
	}
	return -1;
}

static void
ebind_flush(void)
{
	pset_id_t e_pset, p_pset;

	if (!find_psets(&e_pset, &p_pset) || !pset_has_cpu_up(e_pset)) {
		return;
	}
	for (unsigned int i = 0; i < EBIND_PENDING; i++) {
		thread_t th = os_atomic_xchg(&ebind_pending[i], THREAD_NULL, relaxed);

		if (th == THREAD_NULL) {
			continue;
		}
		if (th->active && th->th_bound_pset_id == THREAD_BOUND_PSET_NONE && th->bound_processor == PROCESSOR_NULL &&
		    thread_soft_bind_pset_id(th, e_pset, 0) == KERN_SUCCESS) {
			ebind_say(th, "a thread that asked at boot");
		}
		thread_deallocate(th);
	}
}

static uint32_t
fixthr_ms_of(uint64_t tid, int e)
{
	uint64_t n = 0;

	for (unsigned int i = 0; i < FIXTHR_MAX && fixthr[i].task != TASK_NULL; i++) {
		if (fixthr[i].tid == tid) {
			n = e < 0 ? fixthr[i].n[0] + fixthr[i].n[1] : fixthr[i].n[e];
		}
	}
	return (uint32_t)(n * samp_unit_us / 1000);
}

/* the threads the cap holds, once a report: calm ones (and ended ones) let go */
static void
rt_cap_release(pset_id_t e_pset, uint32_t limit_ms)
{
	for (unsigned int i = 0; i < CAP_MAX; i++) {
		thread_t th = cap_bound[i].th;
		uint32_t used;

		if (th == THREAD_NULL) {
			continue;
		}
		used = th->active ? fixthr_ms_of(th->thread_id, -1) : 0;
		cap_bound[i].calm = used * 2 < limit_ms ? cap_bound[i].calm + 1 : 0;
		{
			/* (the thread's reference holds its task's: get_threadtask() is safe while it is ours) */
			task_t task = th->active ? get_threadtask(th) : TASK_NULL;
			/* a task that has become UI since (the foreground app now) is let go at once: the cap never holds UI work */
			bool ui = task != TASK_NULL && task_is_ui(task);

			if (cap_bound[i].calm >= CAP_RELEASE || !th->active || ui) {
				char line[140];

				if (th->active && th->th_bound_pset_id == e_pset) {
					(void)thread_soft_bind_pset_id(th, THREAD_BOUND_PSET_NONE, THREAD_UNBIND);
				}
				if (cap_lines++ < CAP_LINES) {
					snprintf(line, sizeof(line), "amp: rt_cap: released thread %llu of %s%s\n", (unsigned long long)th->thread_id,
					    task != TASK_NULL ? task_best_name(task) : "(ended)", ui ? " (UI now)" : "");
					amp_say(line);
				}
				thread_deallocate(th);
				cap_bound[i].th = THREAD_NULL;
			}
		}
	}
}

/*
 * Once a report, from the amp thread with no lock held, before report_top() clears the samples: the amp_fixthr_ms lines and
 * the amp_rt_cap binding (see above).
 */
static void
rt_fix_window(void)
{
	struct { task_t task; uint32_t p, e; } ct[8];
	struct {
		char task[20], name[MAXTHREADNAMESIZE];
		int pid, pri, base, mode;
		uint64_t tid;
		uint32_t p, e;
		bool was_bound;
	} rep[CAP_REPS];
	struct { task_t task; char name[20]; int pid; uint32_t p, e; uint64_t tids[CAP_MAX]; unsigned int nt, nrt; } capped[3];
	thread_t bind[CAP_MAX];
	unsigned int nct = 0, nrep = 0, ncap = 0, nbind = 0;
	uint32_t cap_ms = (uint32_t)((uint64_t)AMP_PERIOD_MS * rt_cap_pct / 100);
	pset_id_t e_pset, p_pset;
	bool psets = find_psets(&e_pset, &p_pset);

	if (!psets || samp_unit_us == 0) {
		return;
	}
	if (rt_cap_on) {
		rt_cap_release(e_pset, cap_ms);
	}
	if (!fixthr_ms && !rt_cap_on) {
		return;
	}
	/* per task: its FIX ms on P and on E */
	for (unsigned int i = 0; i < FIXTHR_MAX && fixthr[i].task != TASK_NULL; i++) {
		unsigned int k;

		for (k = 0; k < nct && ct[k].task != fixthr[i].task; k++) {
		}
		if (k == nct) {
			if (nct == 8) {
				continue;
			}
			ct[nct].task = fixthr[i].task;
			ct[nct].p = ct[nct].e = 0;
			nct++;
		}
		ct[k].p += (uint32_t)((uint64_t)fixthr[i].n[0] * samp_unit_us / 1000);
		ct[k].e += (uint32_t)((uint64_t)fixthr[i].n[1] * samp_unit_us / 1000);
	}
	lck_mtx_lock(&tasks_threads_lock);
	for (unsigned int k = 0; k < nct; k++) {
		bool diag = fixthr_ms && ct[k].p + ct[k].e > fixthr_ms;
		bool cap = rt_cap_on && ct[k].p > cap_ms;
		char name[20] = "?";
		int role;
		task_t t = ct[k].task;
		bool used[FIXTHR_MAX] = { false };

		if ((!diag && !cap) || nrep + 4 > CAP_REPS || ncap == 3 ||
		    !task_info_locked(t, name, sizeof(name), &role) || task_is_ui(t)) {
			continue;
		}
		if (cap) {
			capped[ncap].task = t;
			strlcpy(capped[ncap].name, name, sizeof(capped[ncap].name));
			capped[ncap].pid = task_pid(t);
			capped[ncap].p = ct[k].p;
			capped[ncap].e = ct[k].e;
			capped[ncap].nt = 0;
			capped[ncap].nrt = 0;
		}
		task_lock(t);
		for (unsigned int r = 0; r < 4; r++) {
			unsigned int best = FIXTHR_MAX;
			thread_t th;

			for (unsigned int i = 0; i < FIXTHR_MAX && fixthr[i].task != TASK_NULL; i++) {
				if (fixthr[i].task == t && !used[i] &&
				    (best == FIXTHR_MAX || fixthr[i].n[0] + fixthr[i].n[1] > fixthr[best].n[0] + fixthr[best].n[1])) {
					best = i;
				}
			}
			if (best == FIXTHR_MAX) {
				break;
			}
			used[best] = true;
			queue_iterate(&t->threads, th, thread_t, task_threads) {
				if (th->thread_id == fixthr[best].tid) {
					uint32_t p = (uint32_t)((uint64_t)fixthr[best].n[0] * samp_unit_us / 1000);
					spl_t sp = splsched();
					uint32_t bound;
					bool rt;

					thread_lock(th);
					if (diag) {
						rep[nrep].pri = th->sched_pri;
						rep[nrep].base = th->base_pri;
						rep[nrep].mode = (int)th->sched_mode;
					}
					bound = th->th_bound_pset_id;
					/* (or real-time demoted for now: failsafe, throttled, rt disallowed; saved_mode is what it returns to) */
					rt = th->sched_mode == TH_MODE_REALTIME ||
					    ((th->sched_flags & TH_SFLAG_DEMOTED_MASK) && th->saved_mode == TH_MODE_REALTIME);
					thread_unlock(th);
					splx(sp);
					if (diag) {
						strlcpy(rep[nrep].task, name, sizeof(rep[nrep].task));
						rep[nrep].pid = task_pid(t);
						rep[nrep].tid = th->thread_id;
						rep[nrep].p = p;
						rep[nrep].e = (uint32_t)((uint64_t)fixthr[best].n[1] * samp_unit_us / 1000);
						rep[nrep].was_bound = bound != THREAD_BOUND_PSET_NONE;
						rep[nrep].name[0] = '\0';
						if (get_bsdthread_info(th) != NULL) {
							bsd_getthreadname(get_bsdthread_info(th), rep[nrep].name);
						}
						nrep++;
					}
					if (cap && rt && p >= 100) {
						/* a real-time thread (the HAL's I/O thread) is never bound to E: it would miss its deadlines */
						capped[ncap].nrt++;
					} else if (cap && p >= 100 && bound == THREAD_BOUND_PSET_NONE && th->bound_processor == PROCESSOR_NULL &&
					    nbind < CAP_MAX && capped[ncap].nt < CAP_MAX) {
						thread_reference(th);
						bind[nbind++] = th;
						capped[ncap].tids[capped[ncap].nt++] = th->thread_id;
					}
					break;
				}
			}
		}
		task_unlock(t);
		ncap += cap;
	}
	lck_mtx_unlock(&tasks_threads_lock);

	for (unsigned int i = 0; i < nrep && fixthr_lines < FIXTHR_LINES; i++, fixthr_lines++) {
		char line[160];

		snprintf(line, sizeof(line), "amp: fixthr %s[%d] tid %llu '%s' pri %d base %d mode %d P ms %u E ms %u bound %s\n", rep[i].task,
		    rep[i].pid, (unsigned long long)rep[i].tid, rep[i].name, rep[i].pri, rep[i].base, rep[i].mode, rep[i].p, rep[i].e,
		    rep[i].was_bound ? "E" : "-");
		amp_say(line);
	}
	for (unsigned int i = 0; i < ncap; i++) {
		char line[200];
		int at = snprintf(line, sizeof(line), "amp: rt_cap: %s[%d] FIX P %u ms E %u ms in %u s (limit %u): ", capped[i].name,
		    capped[i].pid, capped[i].p, capped[i].e, AMP_PERIOD_MS / 1000, cap_ms);

		at += snprintf(line + at, sizeof(line) - at, capped[i].nt ? "thread(s)" : "no thread to bind (all bound already or under 100 ms)");
		for (unsigned int k = 0; k < capped[i].nt && at < (int)sizeof(line) - 32; k++) {
			at += snprintf(line + at, sizeof(line) - at, " %llu", (unsigned long long)capped[i].tids[k]);
		}
		at += snprintf(line + at, sizeof(line) - at, "%s", capped[i].nt ? " bound to E" : "");
		if (capped[i].nrt && at < (int)sizeof(line) - 2) {
			at += snprintf(line + at, sizeof(line) - at, "; %u real-time thread(s) left alone", capped[i].nrt);
		}
		if (at > (int)sizeof(line) - 2) {
			at = (int)sizeof(line) - 2;     /* (snprintf says what it would have written: never past the line) */
		}
		snprintf(line + at, sizeof(line) - at, "\n");
		if (cap_lines++ < CAP_LINES) {
			amp_say(line);
		}
	}
	for (unsigned int k = 0; k < nbind; k++) {
		thread_t th = bind[k];
		unsigned int i;

		for (i = 0; i < CAP_MAX && cap_bound[i].th != THREAD_NULL; i++) {
		}
		/* (unbound still: the thread may have bound itself since the walk) */
		if (i == CAP_MAX || th->th_bound_pset_id != THREAD_BOUND_PSET_NONE ||
		    thread_soft_bind_pset_id(th, e_pset, 0) != KERN_SUCCESS) {
			thread_deallocate(th);
			continue;
		}
		cap_bound[i].th = th;
		cap_bound[i].calm = 0;
	}
}

static void
amp_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();
	uint64_t bucket_before[2][TH_BUCKET_SCHED_MAX] = { { 0 } }, ui_ticks;
	uint64_t budget_before[6] = { 0 };

	nanoseconds_to_absolutetime((hakios_amp_ui_spill ? 250 : 500) * NSEC_PER_MSEC, &ui_ticks);

	for (;;) {
		char line[400];         /* (300 before the look's fields: with amp_ui_spill and a budget too the line is ~350) */
		uint64_t now, ns, busy[MAX_CPU_TYPES] = { 0 }, total[MAX_CPU_TYPES] = { 0 };
		int at;

		uint64_t loops = 0, last_ui = 0, end_ns, now_ns;

		clock_interval_to_deadline(AMP_PERIOD_MS, NSEC_PER_MSEC, &end_ns);
		do {
			delay_for_interval(samp_ms ? samp_ms : 250, NSEC_PER_MSEC);
			loops++;
			if (samp_ms) {
				sample_once();
			}
			now_ns = mach_absolute_time();
			if ((ui_mode || look_on) && now_ns - last_ui >= ui_ticks) {
				last_ui = now_ns;
				ui_policy_apply();
			}
		} while (now_ns < end_ns);
		samp_unit_us = loops ? (uint64_t)AMP_PERIOD_MS * 1000 / loops : 0;
		now = mach_absolute_time();
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, b;
			cluster_type_t type = topology->cpus[i].cluster_type;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			b = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			busy[type] += b;
			total[type] += now - then;
		}
		absolutetime_to_nanoseconds(now, &ns);
		at = snprintf(line, sizeof(line), "amp: at %llu P %llu%% E %llu%% |", ns / 1000000,
		    total[CLUSTER_TYPE_P] ? 100 * busy[CLUSTER_TYPE_P] / total[CLUSTER_TYPE_P] : 0,
		    total[CLUSTER_TYPE_E] ? 100 * busy[CLUSTER_TYPE_E] / total[CLUSTER_TYPE_E] : 0);
		for (int b = 0; b < TH_BUCKET_SCHED_MAX; b++) {
			uint64_t p = os_atomic_load(&hakios_amp_time[0][b], relaxed), e = os_atomic_load(&hakios_amp_time[1][b], relaxed);

			at += snprintf(line + at, sizeof(line) - at, " %s %llu/%llu", bucket_name[b], to_ms(p - bucket_before[0][b]),
			    to_ms(e - bucket_before[1][b]));
			bucket_before[0][b] = p;
			bucket_before[1][b] = e;
		}
		at += snprintf(line + at, sizeof(line) - at, " ui=%u demoted_tgs=%u", ui_mode, ui_demoted);
		if ((ui_mode || look_on) && at < (int)sizeof(line) - 64) {
			/* the look: groups seen, flagged ui_critical (since boot), moved by amp_lesser (since boot); amp_spin: bound now/since boot */
			at += snprintf(line + at, sizeof(line) - at, " look=%u crit=%u lesser=%u spin=%u/%u", ui_tgs_seen, ui_marked, lesser_moved,
			    spin_bound_n, spin_bound_total);
		}
		if (hakios_amp_ui_spill) {
			at += snprintf(line + at, sizeof(line) - at, " ui_displace=%llu ui_spill=%llu tgs=%u tgs_dropped=%u",
			    os_atomic_load(&hakios_amp_ui_displace, relaxed), os_atomic_load(&hakios_amp_ui_spill_n, relaxed), ui_tgs_seen, ui_tgs_dropped);
		}
		if (hakios_amp_keep_abs[TH_BUCKET_FIXPRI] || hakios_amp_keep_abs[TH_BUCKET_SHARE_FG] || hakios_amp_keep_abs[TH_BUCKET_SHARE_IN]) {
			/* with a budget: since the last line, the budget steals by bucket (an E processor took a thread that had waited its budget) and the timers that woke them */
			uint64_t now_budget[6] = {
				os_atomic_load(&hakios_amp_budget_steals[TH_BUCKET_FIXPRI], relaxed),
				os_atomic_load(&hakios_amp_budget_steals[TH_BUCKET_SHARE_FG], relaxed),
				os_atomic_load(&hakios_amp_budget_steals[TH_BUCKET_SHARE_IN], relaxed),
				os_atomic_load(&hakios_amp_budget_timers, relaxed), os_atomic_load(&hakios_amp_budget_idle_timers, relaxed),
				os_atomic_load(&hakios_amp_budget_armed, relaxed)
			};
			at += snprintf(line + at, sizeof(line) - at, " budget_steals=%llu/%llu/%llu budget_timers=%llu budget_idle=%llu budget_armed=%llu",
			    now_budget[0] - budget_before[0], now_budget[1] - budget_before[1], now_budget[2] - budget_before[2],
			    now_budget[3] - budget_before[3], now_budget[4] - budget_before[4], now_budget[5] - budget_before[5]);
			memcpy(budget_before, now_budget, sizeof(budget_before));
		}
		snprintf(line + at, sizeof(line) - at, "\n");
		amp_say(line);
		if (samp_ms) {
			rt_fix_window();
			bzero(fixthr, sizeof(fixthr));
			report_icons();
			report_top(now - then);
		}
		if (ktop_on) {
			report_ktop();
		}
		if (ksamp_on && samp_ms) {
			report_ksamp();
		}
		if (pwait_on) {
			report_presenter();
		}
		ebind_flush();
		then = now;
	}
}

/* boot-arg amp=1 (osfmk/arm64/machine_routines.c): the statistics thread */
void
hakios_amp_start(void)
{
	thread_t thread;

	if (!hakios_amp_enabled) {
		return;
	}
	{
		extern void hakios_sched_edge_edges_init(void);        /* (sched_clutch.c: the P <-> E edges, never set up otherwise) */

		hakios_sched_edge_edges_init();
	}
	PE_parse_boot_argn("amp_samp", &samp_ms, sizeof(samp_ms));
	PE_parse_boot_argn("amp_ktop", &ktop_on, sizeof(ktop_on));
	PE_parse_boot_argn("amp_ksamp", &ksamp_on, sizeof(ksamp_on));
	PE_parse_boot_argn("amp_pwait", &pwait_on, sizeof(pwait_on));
	PE_parse_boot_argn("amp_look", &look_on, sizeof(look_on));
	PE_parse_boot_argn("amp_lesser", &lesser_on, sizeof(lesser_on));
	PE_parse_boot_argn("amp_icons_e", &icons_e, sizeof(icons_e));
	PE_parse_boot_argn("amp_lesser_names", lesser_names, sizeof(lesser_names));
	PE_parse_boot_argn("amp_spin", &spin_on, sizeof(spin_on));
	PE_parse_boot_argn("amp_fixthr_ms", &fixthr_ms, sizeof(fixthr_ms));
	PE_parse_boot_argn("amp_rt_cap", &rt_cap_on, sizeof(rt_cap_on));
	PE_parse_boot_argn("amp_rt_cap_pct", &rt_cap_pct, sizeof(rt_cap_pct));
	PE_parse_boot_argn("amp_ui", &ui_mode, sizeof(ui_mode));
	PE_parse_boot_argn("amp_ui_names", ui_names, sizeof(ui_names));
	/* amp_ui_spill=1 (needs the look amp_ui= makes: it turns it on): FG and IN work of non-UI groups goes to E too */
	PE_parse_boot_argn("amp_ui_spill", &hakios_amp_ui_spill, sizeof(hakios_amp_ui_spill));
	if (hakios_amp_ui_spill && !ui_mode) {
		ui_mode = 1;
	}
	{
		char line[300];

		/* what the look will do, once at boot (its effects: the "amp: lesser:" and "amp: spin:" lines, and look= ... in "amp: at") */
		snprintf(line, sizeof(line), "amp: look=%u (every %u ms) amp_ui=%u ui_critical=%u: %s; amp_lesser=%u: %s; amp_spin=%u: %s\n",
		    look_on || ui_mode, hakios_amp_ui_spill ? 250 : 500, ui_mode, hk_ui_critical,
		    (look_on || ui_mode) && hk_ui_critical ? "the amp_ui_names' groups flagged critical" : "no group flagged critical",
		    lesser_on, !(look_on || ui_mode) ? "off (no look)" : ui_mode ? "off (amp_ui's placement instead)" :
		    lesser_on ? "every group's UT and BG preferred on E, the rest on P" : "group preferences left alone",
		    spin_on, (look_on || ui_mode) && lesser_on && spin_on ? "yield-loop threads of non-UI tasks bound to E" : "off");
		amp_say(line);
	}
	if (kernel_thread_start(amp_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
