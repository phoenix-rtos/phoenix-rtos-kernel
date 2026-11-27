/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Thread manager
 *
 * Copyright 2012-2015, 2017, 2018, 2020 Phoenix Systems
 * Copyright 2001, 2005-2006 Pawel Pisarczyk
 * Author: Pawel Pisarczyk, Jacek Popko, Jan Sikorski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "include/errno.h"
#include "include/signal.h"
#include "include/time.h"
#include "threads.h"
#include "lib/lib.h"
#include "posix/posix.h"
#include "log/log.h"
#include "resource.h"
#include "msg.h"
#include "ports.h"
#include "perf/trace-events.h"
#include "schedprof.h"

#define TIME_T_MAX 0x7FFFFFFFFFFFFFFFLL /* LLONG_MAX */

_Static_assert((PH_CLK_TCK * SYSTICK_INTERVAL) <= 1000000,
		"times() would report the user/system split finer than the scheduler samples it");

/* clang-format off */
enum { event_scheduling, event_waking, event_preempted };
/* clang-format on */

#define UNLOCK_DONT_YIELD 0
#define UNLOCK_DO_YIELD   1
#define UNLOCK_TRY        0
#define UNLOCK_FORCE      1

#define THREAD_WAIT_INTERRUPTIBLE (1U << 0)
#define THREAD_WAIT_EXCLUSIVE     (1U << 1) /* reject a second waiter (unlocked exclusive conditional) */

/* Signal default actions */
#define SIGNAL_TERMINATE        0
#define SIGNAL_TERMINATE_THREAD 1
#define SIGNAL_IGNORE           2

const struct lockAttr proc_lockAttrDefault = { .type = PH_LOCK_NORMAL, .protocol = PH_LOCK_PROTO_INHERIT, .robust = PH_LOCK_STALLED };

/* Special empty queue value used to wakeup next enqueued thread. This is used to implement sticky conditions */
static thread_t *const wakeupPending = (void *)-1;


#define NO_WAKEUP ((time_t) - 1)


typedef struct _sched_window_t {
	thread_t *ready[NPRIOS];
	/*
	 * TODO: optimize and split readyBitmask into u32/u64 bitmask table depending
	 * on the platform size. Currently, this is suboptimal for 32-bit platforms.
	 */
	u64 readyBitmask;
	rbtree_t sleeping;
	time_t sleepMin;              /* minimum wakeup time from sleeping tree of this window */
	unsigned int sleepMinClaimed; /* CPU ID that claimed the task of waking up current sleepMin */
} sched_window_t;


/* Per CPU scheduler state - kept together, read on every reschedule */
typedef struct {
	syspage_sched_cycle_t *cycle; /* Scheduler cycle configuration */
	sched_window_t *bgWindow;     /* Background window of the cycle (windows[cycle->bgId]) */
	size_t actWindow;             /* Currently scheduled window */
	unsigned int claimGen;        /* threads_common.claimGen at the last full wakeup evaluation */
	u8 timerRearm;                /* Wakeup timer fired (or not armed yet), the next reschedule must program it */
} sched_cpu_t;


static struct {
	vm_map_t *kmap;
	spinlock_t spinlock;
	lock_t lock;

	sched_window_t window0;   /* Window 0 - kernel threads and default partition, embedded to save an indirection */
	sched_window_t **windows; /* windows[0] == &window0 */
	sched_cpu_t *cpus;
	unsigned int claimGen; /* Incremented whenever a sleepMinClaimed is dropped - a CPU may have a new wakeup to claim */
#ifdef HAL_TIMER_WAKEUP_SHARED
	time_t timerArmedAt; /* Absolute deadline the wakeup timer shared by all CPUs is armed for */
#endif
	thread_t **current;
#ifdef CPUTIME_SPLIT_ENABLE
	spinlock_t *cpuSpinlock;
#endif

	time_t utcoffs;

	/* Synchronized by mutex */
	unsigned int idcounter;
	idtree_t id;

	intr_handler_t timeintrHandler;

#ifdef PENDSV_IRQ
	intr_handler_t pendsvHandler;
#endif

	/* Synchronized by spinlock */
	thread_t *ghosts;
	thread_t *reaper;

	/* Debug */
	unsigned char stackCanary[16];
	time_t prev;
} threads_common;

_Static_assert(NPRIOS <= sizeof(threads_common.windows[0]->readyBitmask) * 8U, "NPRIOS must fit into ready bitmask type");

static thread_t *_proc_current(void);
static void _proc_threadDequeue(thread_t *t);
static void _proc_threadDequeueAt(thread_t *t, time_t now);
static int _proc_threadWait(thread_t **queue, time_t timeout, spinlock_ctx_t *scp);
static void _threads_cpuTimeMode(thread_t *t, int kernel);
static void _threads_cpuTimeToProcess(const thread_t *t);


static time_t _proc_gettimeRaw(void)
{
	SCHEDPROF_L2_DECL_T0;
	SCHEDPROF_CNT(sc_gettime);
	time_t now = hal_timerGetUs();
	SCHEDPROF_L2_SINCE_T0(sp_gettime);

	LIB_ASSERT(now >= threads_common.prev, "timer non-monotonicity detected (%llu < %llu)", now, threads_common.prev);

	threads_common.prev = now;

	return now;
}


static int threads_sleepcmp(rbnode_t *n1, rbnode_t *n2)
{
	thread_t *t1 = lib_treeof(thread_t, sleeplinkage, n1);
	thread_t *t2 = lib_treeof(thread_t, sleeplinkage, n2);

	/* parasoft-suppress-next-line MISRAC2012-DIR_4_1 "Variable pass to lib_treeof will not be NULL, so lib_treeof will not be NULL either" */
	if (t1->wakeup != t2->wakeup) {
		return (t1->wakeup > t2->wakeup) ? 1 : -1;
	}
	else {
		return (proc_getTid(t1) > proc_getTid(t2)) ? 1 : -1;
	}
}

/*
 * Thread monitoring
 */

static int _proc_threadWakeup(thread_t **queue);
static int _proc_threadBroadcast(thread_t **queue);


/*
 * Note: always called with threads_common.spinlock set.
 * `now` is a time sampled by the caller on the same path (avoids a clock read per event).
 */
static void _threads_updateWaits(thread_t *t, int type, time_t now)
{
	time_t wait;

	if (type == event_waking || type == event_preempted) {
		t->readyTime = now;
	}
	else if (type == event_scheduling) {
		wait = now - t->readyTime;

		if (t->maxWait < wait) {
			t->maxWait = wait;
		}
	}
	else {
		/* No action required */
	}
}


static void _threads_scheduling(thread_t *t, time_t now)
{
	_threads_updateWaits(t, event_scheduling, now);
	trace_eventThreadScheduling(proc_getTid(t));
}


static void _threads_preempted(thread_t *t, time_t now)
{
	_threads_updateWaits(t, event_preempted, now);
	trace_eventThreadPreempted(proc_getTid(t));
}


static void _threads_enqueued(thread_t *t)
{
	/* Wait statistics only track ready threads, nothing to update */
	trace_eventThreadEnqueued(proc_getTid(t));
}


static void _threads_waking(thread_t *t, time_t now)
{
	_threads_updateWaits(t, event_waking, now);
	trace_eventThreadWaking(proc_getTid(t));
}


/*
 * Scheduling windows helpers
 */


static int threads_nonBackroundSchedWindows(const syspage_sched_cycle_t *cycle)
{
	return (cycle->len > 0U) ? 1 : 0;
}


static size_t proc_getSchedWindowId(const process_t *process)
{
	if ((process != NULL) && (process->partition != NULL)) {
		return process->partition->config->schedWindow;
	}
	else {
		/* Kernel threads are executing in special window 0 */
		return 0;
	}
}


static sched_window_t *proc_getSchedWindow(const process_t *process)
{
	return threads_common.windows[proc_getSchedWindowId(process)];
}


/* Ready queue window of a thread - window 0 (schedulable in every window) while it holds a lock awaited from another window */
static sched_window_t *_proc_threadSchedWindow(const thread_t *t)
{
	return t->schedWindow;
}


/* Keeps the claim check skippable - see _threads_schedule() */
static void _threads_claimDrop(sched_window_t *window)
{
	window->sleepMinClaimed = (unsigned int)-1;
	++threads_common.claimGen;
}


static time_t threads_schedWindowsCycleDuration(const syspage_sched_cycle_t *cycle)
{
	return cycle->windows[cycle->len - 1U].stop;
}


/*
 * Time management
 */


/*
 * Only tracks the earliest wakeup of the window. The timer is programmed (and the wakeup
 * claimed) by _threads_schedule(), which always follows a sleeping tree change.
 * Note: sleepMin may be in the past - consumers clamp it.
 */
static void _threads_updateWakeup(thread_t *minimum, sched_window_t *window)
{
	window->sleepMin = (minimum != NULL) ? minimum->wakeup : NO_WAKEUP;
}


static void _readyAdd(thread_t *t, sched_window_t *window)
{
	int sidx = (int)t->priority + PRIO_OFFSET;
	unsigned int idx = (unsigned int)sidx;

	LIB_ASSERT_THREADS((sidx >= 0) && (sidx < (int)NPRIOS), "bad idx");
	LIB_ASSERT_THREADS(LIST_BELONGS(window->ready[idx], t) == 0, "thread already on the ready list");

	LIST_ADD(&window->ready[idx], t);
	window->readyBitmask |= ((u64)1U << idx);
}


static void _readyRemove(thread_t *t, sched_window_t *window)
{
	int sidx = (int)t->priority + PRIO_OFFSET;
	unsigned int idx = (unsigned int)sidx;

	LIB_ASSERT_THREADS((sidx >= 0) && (sidx < (int)NPRIOS), "bad idx");
	LIB_ASSERT_THREADS(LIST_BELONGS(&window->ready[idx], t) != 0, "thread is not on the ready list");

	LIST_REMOVE(&window->ready[idx], t);
	if (window->ready[idx] == NULL) {
		window->readyBitmask &= ~((u64)1U << idx);
	}
}


/* bgWindow is never NULL, window 0 is merged in only if it isn't the background window itself */
static unsigned int _readyMinPrioIdx(sched_window_t *fgWindow, sched_window_t *bgWindow)
{
	/* TODO: replace with __builtin_ctzll once GOT issues in sparc libgcc are resolved. */
	u32 high, low;
	u64 combinedMask = bgWindow->readyBitmask;
	if (bgWindow != &threads_common.window0) {
		combinedMask |= threads_common.window0.readyBitmask;
	}
	if (fgWindow != NULL) {
		combinedMask |= fgWindow->readyBitmask;
	}

	if (combinedMask == 0ULL) {
		return NPRIOS;
	}

	low = (u32)combinedMask;
	if (low != 0U) {
		return hal_cpuGetFirstBit(low);
	}

	high = (u32)(combinedMask >> 32);
	return hal_cpuGetFirstBit(high) + 32U;
}


static void _threads_sleepingInsert(thread_t *t, time_t timeout)
{
	sched_window_t *window = t->ownWindow;
	thread_t *minimum = lib_treeof(thread_t, sleeplinkage, lib_rbMinimum(window->sleeping.root));

	t->wakeup = timeout;

	if ((minimum == NULL) || (t->wakeup < minimum->wakeup)) {
		minimum = t;
		_threads_claimDrop(window);
	}

	(void)lib_rbInsert(&window->sleeping, &t->sleeplinkage);
	_threads_updateWakeup(minimum, window);
}


static void _threads_dequeueAwakening(time_t now, sched_window_t *window, unsigned int cpuId)
{
	thread_t *t;
#ifdef SCHED_PROF
	int woke = 0;
#endif

	/*
	 * Wake all due sleepers regardless of which CPU claimed the wakeup - the claim only says which
	 * CPU programmed its timer for it. Waking only on the claiming CPU delays wakeups (by a tick
	 * or more) whenever the timer interrupt arrives elsewhere or before the claim was taken:
	 * periodic tick rotated between CPUs, return from low power mode (hal_cpuLowPower()) with
	 * a periodic timer, or a wakeup timer shared between CPUs.
	 */
	if ((window->sleepMin == NO_WAKEUP) || (window->sleepMin > now)) {
		/* Nothing due - the claiming CPU's timer has fired, the next reschedule has to claim again */
		if (window->sleepMinClaimed == cpuId) {
			_threads_claimDrop(window);
		}
		return;
	}

	for (;;) {
		t = lib_treeof(thread_t, sleeplinkage, lib_rbMinimum(window->sleeping.root));

		if (t == NULL || t->wakeup > now) {
			break;
		}

#ifdef SCHED_PROF
		woke = 1;
		if ((schedprof_common.wokeFirst < 0) || (t->wakeup < schedprof_common.wokeFirst)) {
			schedprof_common.wokeFirst = t->wakeup;
		}
#endif
		_proc_threadDequeueAt(t, now);
		hal_cpuSetReturnValue(t->context, (void *)-ETIME);
	}

#ifdef SCHED_PROF
	if ((woke != 0) && (window->sleepMinClaimed != cpuId)) {
		SCHEDPROF_CNT(sc_wokeUnclaimed);
	}
#endif

	_threads_updateWakeup(t, window);

	_threads_claimDrop(window);
}


static int threads_timeintr(unsigned int n, cpu_context_t *context, void *arg)
{
	time_t now;
	spinlock_ctx_t sc;
	unsigned int cpuId = hal_cpuGetID();
	sched_cpu_t *cpu = &threads_common.cpus[cpuId];
	SCHEDPROF_DECL_T0;

	(void)context;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	SCHEDPROF_CNT(sc_timeintr);
	cpu->timerRearm = 1U;
#ifdef SCHED_PROF
	schedprof_common.wokeFirst = -1;
#endif
	now = _proc_gettimeRaw();
	SCHEDPROF_STAMP(tStaleNow);
	if (threads_nonBackroundSchedWindows(cpu->cycle) != 0) {
		_threads_dequeueAwakening(now, threads_common.windows[cpu->actWindow], cpuId);
	}
	_threads_dequeueAwakening(now, cpu->bgWindow, cpuId);
	if (cpu->bgWindow != &threads_common.window0) {
		_threads_dequeueAwakening(now, &threads_common.window0, cpuId);
	}

#ifdef SCHED_PROF
	if (schedprof_common.wokeFirst >= 0) {
		SCHEDPROF_CNT(sc_timeintrWoke);
		SCHEDPROF_ADD(sp_lateUs, now - schedprof_common.wokeFirst);
		schedprof_common.tIrqWoke = schedprof_t0;
	}
	else if (cpu->bgWindow->sleepMin != NO_WAKEUP) {
		SCHEDPROF_CNT(sc_timeintrEarly);
	}
#endif

	SCHEDPROF_SINCE_T0(sp_timeintr);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	/* Invoke scheduler */
	return 1;
}


/*
 * Threads management
 */


static void proc_lockForceUnlock(lock_t *lock, int doYield);


__attribute__((noreturn)) void threads_halt(void)
{
	spinlock_ctx_t sc;

	/*
	 * Take the threads spinlock and not release it - this is an attempt to stop other cores in SMP from
	 * continuing to execute code (they should eventually hang trying to run the scheduler).
	 */
	hal_spinlockSet(&threads_common.spinlock, &sc);
	for (;;) {
		hal_cpuHalt();
	}

	__builtin_unreachable();
}


static void thread_destroy(thread_t *thread)
{
	process_t *process;
	spinlock_ctx_t sc;

	trace_eventThreadEnd(thread);

	/* No need to protect thread->locks access with threads_common.spinlock */
	/* The destroyed thread is a ghost and no thread (except for the current one) can access it */
	while (thread->locks != NULL) {
		proc_lockForceUnlock(thread->locks, UNLOCK_DO_YIELD);
	}

	if (thread->execdata != NULL) {
		thread->kstack = thread->execkstack;
		proc_vforkedDied(thread, FORKED);
	}
	vm_kfree(thread->kstack);

	process = thread->process;
	if (process != NULL) {
		hal_spinlockSet(&threads_common.spinlock, &sc);

		_threads_cpuTimeToProcess(thread);

		LIST_REMOVE_EX(&process->threads, thread, procnext, procprev);
		LIST_ADD_EX(&process->ghosts, thread, procnext, procprev);
		(void)_proc_threadBroadcast(&process->reaper);

		hal_spinlockClear(&threads_common.spinlock, &sc);
		(void)proc_put(process);
	}
	else {
		vm_kfree(thread);
	}
}


thread_t *threads_findThread(int tid)
{
	thread_t *t;

	(void)proc_lockSet(&threads_common.lock);
	t = lib_treeof(thread_t, idlinkage, lib_idtreeFind(&threads_common.id, tid));
	if (t != NULL) {
		++t->refs;
	}
	(void)proc_lockClear(&threads_common.lock);

	return t;
}


int proc_firstThreadTid(process_t *proc)
{
	spinlock_ctx_t sc;
	int tid;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (proc->threads == NULL) {
		tid = -1;
	}
	else {
		tid = proc_getTid(proc->threads);
	}
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return tid;
}


void threads_put(thread_t *thread)
{
	int refs;

	(void)proc_lockSet(&threads_common.lock);
	refs = --thread->refs;
	if (refs <= 0) {
		lib_idtreeRemove(&threads_common.id, &thread->idlinkage);
	}
	(void)proc_lockClear(&threads_common.lock);

	if (refs <= 0) {
		thread_destroy(thread);
	}
}


static void _threads_cpuTimeCharge(thread_t *t, time_t now)
{
	time_t delta = now - t->lastTime;

	t->lastTime = now;
	t->cpuTime += delta;

	if (t->inKernel != 0U) {
		t->sysTime += delta;
	}
	else {
		t->userTime += delta;
	}
}


static void _threads_cpuTimeToProcess(const thread_t *t)
{
	if (t->process != NULL) {
		t->process->cpuTime += t->cpuTime;
		t->process->userTime += t->userTime;
		t->process->sysTime += t->sysTime;
	}
}


/*
 * Always called with the cpuSpinlock of the cpu running t set - or, from the
 * scheduler, with threads_common.spinlock set, which keeps every reader out as well.
 */
static void _threads_cpuTimeMode(thread_t *t, int kernel)
{
#ifdef CPUTIME_SPLIT_ENABLE
	if ((t == NULL) || ((int)t->inKernel == kernel)) {
		return;
	}
	_threads_cpuTimeCharge(t, hal_timerGetUs());
	t->inKernel = (kernel != 0) ? 1U : 0U;
#else
	(void)t;
	(void)kernel;
#endif
}


static void _threads_cpuTimeCalc(thread_t *current, thread_t *selected, cpu_context_t *selCtx, time_t now)
{
	if (current != NULL) {
		_threads_cpuTimeCharge(current, now);
	}

	if ((selected != NULL) && (current != selected)) {
		selected->lastTime = now;
	}

#ifdef CPUTIME_SPLIT_ENABLE
	/*
	 * The context about to be restored says which mode the thread resumes in: a thread
	 * preempted in user space comes back to user space, one that blocked inside a syscall
	 * comes back into the kernel.
	 */
	if (selected != NULL) {
		selected->inKernel = (hal_cpuSupervisorMode(selCtx) != 0) ? 1U : 0U;
	}
#else
	(void)selCtx;
#endif
}


/* Keeps the reported halves adding up to the reported total */
static void _threads_cpuTimeAddInflight(const thread_t *t, time_t inflight, time_t *total, time_t *user, time_t *sys)
{
	*total += inflight;

	if (t->inKernel != 0U) {
		*sys += inflight;
	}
	else {
		*user += inflight;
	}
}


/*
 * Adds up what one thread has run, the mode boundaries it has crossed plus the run it is
 * in the middle of right now. Note: always called with threads_common.spinlock set.
 */
static void _threads_cpuTimeOfThread(const thread_t *t, time_t *total, time_t *user, time_t *sys)
{
#ifdef CPUTIME_SPLIT_ENABLE
	spinlock_ctx_t sc;
#endif
	unsigned int i, ncpus = hal_cpuGetCount();

	for (i = 0; i < ncpus; i++) {
		if (threads_common.current[i] == t) {
			break;
		}
	}

	if (i == ncpus) {
		/* Not running anywhere, so nothing is charging it and the counters are whole */
		*total += t->cpuTime;
		*user += t->userTime;
		*sys += t->sysTime;
	}
	else {
#ifdef CPUTIME_SPLIT_ENABLE
		hal_spinlockSet(&threads_common.cpuSpinlock[i], &sc);
#endif

		*total += t->cpuTime;
		*user += t->userTime;
		*sys += t->sysTime;

		/* cpuTime is only accumulated at mode boundaries - add what it has run since */
		_threads_cpuTimeAddInflight(t, hal_timerGetUs() - t->lastTime, total, user, sys);

#ifdef CPUTIME_SPLIT_ENABLE
		hal_spinlockClear(&threads_common.cpuSpinlock[i], &sc);
#endif
	}
}


#ifdef CPUTIME_SPLIT_ENABLE

static unsigned int _threads_cpuSpinlockSet(const thread_t *t, spinlock_ctx_t *sc)
{
	unsigned int cpu;

	for (;;) {
		cpu = t->cpuId;
		hal_spinlockSet(&threads_common.cpuSpinlock[cpu], sc);
		if (threads_common.current[cpu] == t) {
			return cpu;
		}
		hal_spinlockClear(&threads_common.cpuSpinlock[cpu], sc);
	}
}


void proc_cpuTimeKernelEnter(thread_t *t)
{
	spinlock_ctx_t sc;

	unsigned int cpu = _threads_cpuSpinlockSet(t, &sc);
	_threads_cpuTimeMode(t, 1);
	hal_spinlockClear(&threads_common.cpuSpinlock[cpu], &sc);
}


void proc_cpuTimeKernelLeave(thread_t *t)
{
	spinlock_ctx_t sc;

	unsigned int cpu = _threads_cpuSpinlockSet(t, &sc);
	_threads_cpuTimeMode(t, 0);
	hal_spinlockClear(&threads_common.cpuSpinlock[cpu], &sc);
}


void *proc_cpuTimeIntrEnter(cpu_context_t *ctx)
{
	spinlock_ctx_t sc;
	unsigned int cpu;
	thread_t *t;

	if (hal_cpuSupervisorMode(ctx) != 0) {
		return NULL;
	}

	/* Safe: interrupts are masked */
	cpu = hal_cpuGetID();
	t = threads_common.current[cpu];

	hal_spinlockSet(&threads_common.cpuSpinlock[cpu], &sc);
	_threads_cpuTimeMode(t, 1);
	hal_spinlockClear(&threads_common.cpuSpinlock[cpu], &sc);

	return t;
}


void proc_cpuTimeIntrLeave(void *interrupted)
{
	spinlock_ctx_t sc;
	unsigned int cpu;

	if (interrupted == NULL) {
		return;
	}

	cpu = hal_cpuGetID();

	hal_spinlockSet(&threads_common.cpuSpinlock[cpu], &sc);

	/* Don't update if rescheduled to another thread (the scheduler already does the accounting) */
	if (threads_common.current[cpu] == interrupted) {
		_threads_cpuTimeMode((thread_t *)interrupted, 0);
	}

	hal_spinlockClear(&threads_common.cpuSpinlock[cpu], &sc);
}

#endif


__attribute__((noreturn)) void proc_longjmp(cpu_context_t *ctx)
{
	spinlock_ctx_t sc;
	thread_t *current;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	current = _proc_current();
	current->longjmpctx = ctx;
	(void)hal_cpuReschedule(&threads_common.spinlock, &sc);
	for (;;) {
	}
}


static int _threads_checkSignal(thread_t *selected, process_t *proc);


static int _threads_trySignalDeliver(thread_t *selected, process_t *proc, cpu_context_t *signalCtx, unsigned int oldmask, const int src);


/*
 * Lowers *wakeup (relative to now) to the window's earliest wakeup if this CPU can claim it.
 * Returns 1 if the claim was taken in this call - the timer has to be programmed for it. A claim
 * already held by this CPU means its timer is armed no later than sleepMin (sleepMin only moves
 * earlier through _threads_sleepingInsert(), which drops the claim, and timeintr drops it too).
 */
static int _threads_claimSleepingMin(time_t *wakeup, time_t now, sched_window_t *window, unsigned int cpuId)
{
	if ((window->sleepMinClaimed != (unsigned int)-1) && (window->sleepMinClaimed != cpuId)) {
		/* Already claimed by other CPU */
		return 0;
	}
	if ((window->sleepMin == NO_WAKEUP) || (window->sleepMin >= now + *wakeup)) {
		/* No thread to awaken before wakeup */
		return 0;
	}
	*wakeup = window->sleepMin - now;
	if (window->sleepMinClaimed == cpuId) {
		return 0;
	}
	window->sleepMinClaimed = cpuId;
	return 1;
}


/*
 * Programs the wakeup timer for the window boundary / periodic tick (`wakeup`, relative to `now`)
 * or an earlier sleeper this CPU can claim. `end` is the time sampled for the programming.
 */
static void _threads_wakeupUpdate(sched_cpu_t *cpu, unsigned int cpuId, sched_window_t *actWindow, sched_window_t *bgWindow, time_t wakeup, time_t now, time_t end)
{
	int tick, rearm;

	/*
	 * Set next wakeup before scheduling window finish if window other than background (0) exists.
	 * Otherwise fall back to the periodic tick - but still claim sleepers due up to 1/8 after it
	 * (as the tick would only fire shortly before them, costing an extra interrupt).
	 */
	tick = ((wakeup == NO_WAKEUP) || (wakeup > SYSTICK_INTERVAL + SYSTICK_INTERVAL / 8)) ? 1 : 0;
	if (tick != 0) {
		wakeup = SYSTICK_INTERVAL + SYSTICK_INTERVAL / 8;
	}
	/* Handle sleeping wakeups */
	rearm = (int)cpu->timerRearm;
	if (actWindow != NULL) {
		rearm |= _threads_claimSleepingMin(&wakeup, now, actWindow, cpuId);
	}
	rearm |= _threads_claimSleepingMin(&wakeup, now, bgWindow, cpuId);
	if (bgWindow != &threads_common.window0) {
		rearm |= _threads_claimSleepingMin(&wakeup, now, &threads_common.window0, cpuId);
	}
	if ((tick != 0) && (wakeup == SYSTICK_INTERVAL + SYSTICK_INTERVAL / 8)) {
		/* No sleeper claimed (claims lower wakeup strictly below the limit) */
		wakeup = SYSTICK_INTERVAL;
	}

	/*
	 * With scheduling windows wakeup is relative to `now` sampled on scheduler entry - compensate
	 * for the time spent in the scheduler since then, otherwise every wakeup is late by the
	 * scheduler duration (no-op without windows, now == end)
	 */
	wakeup -= end - now;
	if (wakeup <= 0) {
		wakeup = 1;
	}

	/*
	 * Program the timer only if it fired or a new wakeup was claimed. Otherwise it is still armed
	 * for an earlier or equal deadline: claimed sleepers are unchanged, a window boundary can't
	 * pass before the timer fires and the periodic tick may stay where it is (as before the
	 * scheduler programmed the timer - the time slice of the selected thread ends with the tick).
	 */
#ifdef HAL_TIMER_WAKEUP_SHARED
	/*
	 * One timer for all CPUs: each CPU only knows its own deadlines (windows, claims), so keep the
	 * earliest one armed - program only if the armed deadline passed (the timer fired, its IRQ is
	 * delivered to all CPUs, so all of them reschedule and the earliest target wins) or this CPU
	 * needs an earlier one. `wakeup` is relative to `end` here, the wakeup timer counts the same
	 * clock as hal_timerGetUs(), so it can't fire before timerArmedAt.
	 */
	(void)rearm;
	if ((threads_common.timerArmedAt <= end) || ((end + wakeup) < threads_common.timerArmedAt)) {
		SCHEDPROF_SETWAKEUP((unsigned int)wakeup);
		threads_common.timerArmedAt = end + wakeup;
	}
	else {
		SCHEDPROF_CNT(sc_setwakeupSkip);
	}
#else
	if (rearm != 0) {
		SCHEDPROF_SETWAKEUP((unsigned int)wakeup);
		cpu->timerRearm = 0U;
	}
	else {
		SCHEDPROF_CNT(sc_setwakeupSkip);
	}
	cpu->claimGen = threads_common.claimGen;
#endif
}


/* parasoft-suppress-next-line MISRAC2012-RULE_8_4 "Function is used externally within assembler code" */
int _threads_schedule(unsigned int n, cpu_context_t *context, void *arg)
{
	thread_t *current, *selected = NULL;
	unsigned int idx;
	process_t *proc;
	cpu_context_t *signalCtx, *selCtx = NULL;
	SCHEDPROF_DECL_T0;
	SCHEDPROF_L3_DECL_PHASE;
	unsigned int cpuId = hal_cpuGetID();
	sched_cpu_t *cpu = &threads_common.cpus[cpuId];
	sched_window_t *actWindow = NULL, *bgWindow = cpu->bgWindow;
	time_t wakeup = NO_WAKEUP;
	time_t now = 0, end;
	time_t cycleStartElapsed;
	syspage_sched_cycle_t *cycle = cpu->cycle;
	int windows = threads_nonBackroundSchedWindows(cycle);
	int preempted = 0;

	(void)arg;
	(void)n;
	hal_lockScheduler();
	SCHEDPROF_CNT(sc_schedule);

	trace_eventSchedEnter(cpuId);

	if (windows != 0) {
		/* Window selection needs the time on entry, otherwise a single clock read at the end suffices */
		now = _proc_gettimeRaw();

		/* Update scheduling window to be scheduled in this call */
		cycleStartElapsed = now % threads_schedWindowsCycleDuration(cycle);
		idx = 0;
		while (cycleStartElapsed >= cycle->windows[idx].stop) {
			idx++;
		}
		wakeup = cycle->windows[idx].stop - cycleStartElapsed;

		idx = cycle->windows[idx].id;
		cpu->actWindow = idx;
		actWindow = threads_common.windows[idx];
	}

	current = _proc_current();
	threads_common.current[cpuId] = NULL;

	/* Save current thread context */
	if (current != NULL) {
		current->context = context;

		/* Move thread to the end of queue corresponding to its scheduling window */
		if (current->state == READY) {
			_readyAdd(current, _proc_threadSchedWindow(current));
			preempted = 1;
		}
	}

	/* Select next thread */
	idx = _readyMinPrioIdx(actWindow, bgWindow);
	while (idx < NPRIOS) {
		if ((actWindow != NULL) && (actWindow->ready[idx] != NULL)) {
			selected = actWindow->ready[idx];
			_readyRemove(selected, actWindow);
		}
		else if (bgWindow->ready[idx] != NULL) {
			selected = bgWindow->ready[idx];
			_readyRemove(selected, bgWindow);
		}
		else if ((bgWindow != &threads_common.window0) && (threads_common.window0.ready[idx] != NULL)) {
			/* kernel threads window (already checked as bgWindow if background window is 0) */
			selected = threads_common.window0.ready[idx];
			_readyRemove(selected, &threads_common.window0);
		}

		LIB_ASSERT(selected != NULL, "empty queue marked as nonempty?");

		if (selected->exit == 0U) {
			break;
		}

		if ((hal_cpuSupervisorMode(selected->context) != 0) && (selected->exit < THREAD_END_NOW)) {
			break;
		}

		selected->state = GHOST;
		LIST_ADD(&threads_common.ghosts, selected);
		(void)_proc_threadWakeup(&threads_common.reaper);

		idx = _readyMinPrioIdx(actWindow, bgWindow);
		selected = NULL;
	}

	LIB_ASSERT(selected != NULL, "no threads to schedule");

#ifdef SCHED_PROF
	if (selected == current) {
		SCHEDPROF_CNT(sc_schedSame);
	}
#endif
	SCHEDPROF_L3_PHASE(sp_schedSelect);

	if (selected != NULL) {
		selected->cpuId = cpuId;
		threads_common.current[cpuId] = selected;
		_hal_cpuSetKernelStack(selected->kstack + selected->kstacksz);
		selCtx = selected->context;

		proc = selected->process;
		if ((proc != NULL) && (proc->pmapp != NULL)) {
			/* Switch address space */
			pmap_switch(proc->pmapp);

			/* Check for signals to handle */
			if ((hal_cpuSupervisorMode(selCtx) == 0) && (selected->longjmpctx == NULL)) {
				signalCtx = (void *)((char *)hal_cpuGetUserSP(selCtx) - sizeof(cpu_context_t));
				/* NOTE: Terminating signals are handled during delivery and should not reach this point */
				if (_threads_trySignalDeliver(selected, proc, signalCtx, selected->sigmask, SIG_SRC_SCHED) == 0) {
					selCtx = signalCtx;
				}
			}
		}
		else {
			/* Protects against use after free of process' memory map in SMP environment. */
			pmap_switch(&threads_common.kmap->pmap);
		}

		if (selected->longjmpctx != NULL) {
			selCtx = selected->longjmpctx;
			selected->longjmpctx = NULL;
		}

		if (selected->tls.tls_base != 0U) {
			hal_cpuTlsSet(&selected->tls, selCtx);
		}

		hal_cpuRestore(context, selCtx);

#if defined(STACK_CANARY) || !defined(NDEBUG)
		if ((selected->execkstack == NULL) && (selected->context == selCtx)) {
			LIB_ASSERT_ALWAYS((char *)selCtx > ((char *)selected->kstack + selected->kstacksz - 9U * selected->kstacksz / 10U),
					"pid: %d, tid: %d, kstack: 0x%p, context: 0x%p, kernel stack limit exceeded",
					(selected->process != NULL) ? process_getPid(selected->process) : 0, proc_getTid(selected),
					selected->kstack, selCtx);
		}

		LIB_ASSERT_ALWAYS((selected->process == NULL) || (selected->ustack == NULL) ||
						(hal_memcmp(selected->ustack, threads_common.stackCanary, sizeof(threads_common.stackCanary)) == 0),
				"pid: %d, tid: %d, path: %s, user stack corrupted",
				process_getPid(selected->process), proc_getTid(selected), selected->process->path);
#endif
	}

	SCHEDPROF_L3_PHASE(sp_schedSwitch);

	/* Time for the timer programming, CPU usage and wait statistics */
	end = _proc_gettimeRaw();
	SCHEDPROF_STAMP(tStaleNow);
	if (windows == 0) {
		now = end;
	}

	/*
	 * Nothing to program if the timer hasn't fired and no claim was dropped since this CPU last
	 * evaluated the wakeups: its claims and the claims of others are unchanged and every sleeper
	 * it couldn't claim then was due after the armed deadline (which only gets closer) - the
	 * evaluation would claim nothing and skip programming anyway. A shared timer is compared
	 * against its armed deadline every time.
	 */
#ifndef HAL_TIMER_WAKEUP_SHARED
	if ((cpu->timerRearm == 0U) && (cpu->claimGen == threads_common.claimGen)) {
		SCHEDPROF_CNT(sc_setwakeupSkip);
	}
	else
#endif
	{
		_threads_wakeupUpdate(cpu, cpuId, actWindow, bgWindow, wakeup, now, end);
	}

	/* Accounting after the timer programming - everything in between adds to wakeup lateness */
	if (preempted != 0) {
		_threads_preempted(current, end);
	}
	if (selected != NULL) {
		_threads_scheduling(selected, end);
	}
	_threads_cpuTimeCalc(current, selected, selCtx, end);

	trace_eventSchedExit(cpuId);
	SCHEDPROF_L3_PHASE(sp_schedTail);
	SCHEDPROF_SCHED_EXIT();

	return EOK;
}


/* parasoft-suppress-next-line MISRAC2012-RULE_8_4 "Function is used externally within assembler code" */
int threads_schedule(unsigned int n, cpu_context_t *context, void *arg)
{
	spinlock_ctx_t sc;
	int ret;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	ret = _threads_schedule(n, context, arg);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return ret;
}


static thread_t *_proc_current(void)
{
	thread_t *current;

	current = threads_common.current[hal_cpuGetID()];

	return current;
}


thread_t *proc_current(void)
{
	thread_t *current;
	spinlock_ctx_t sc;

	/* parasoft-begin-suppress MISRAC2012-RULE_14_3 "hal_cpuGetID()'s return value might not be known at compile time for different architectures" */
	if (hal_cpuGetCount() <= 1U) {
		return threads_common.current[0];
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);
	current = _proc_current();
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return current;
}


static int thread_alloc(thread_t *thread)
{
	int id;

	(void)proc_lockSet(&threads_common.lock);
	id = lib_idtreeAlloc(&threads_common.id, &thread->idlinkage, (int)threads_common.idcounter);
	if (id < 0) {
		/* Try from the start */
		threads_common.idcounter = 0;
		id = lib_idtreeAlloc(&threads_common.id, &thread->idlinkage, (int)threads_common.idcounter);
	}

	if (id >= 0) {
		if (threads_common.idcounter == MAX_TID) {
			threads_common.idcounter = 0U;
		}
		else {
			threads_common.idcounter++;
		}
	}
	(void)proc_lockClear(&threads_common.lock);

	return id;
}


void threads_canaryInit(thread_t *t, void *ustack)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);

	t->ustack = ustack;
	if (t->ustack != NULL) {
		hal_memcpy(t->ustack, threads_common.stackCanary, sizeof(threads_common.stackCanary));
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);
}


int proc_threadCreate(process_t *process, startFn_t start, int *id, priority_t priority, size_t kstacksz, void *stack, size_t stacksz, unsigned int sigmask, void *arg)
{
	thread_t *t, *creator;
	spinlock_ctx_t sc;
	int err;

	if (priority < MIN_PRIO || priority > MAX_PRIO) {
		return -EINVAL;
	}
	if ((process != NULL) && (process->partition != NULL) &&
		(priority < process->partition->config->minPriority)) {
		return -EINVAL;
	}

	t = vm_kmalloc(sizeof(thread_t));
	if (t == NULL) {
		return -ENOMEM;
	}

	t->kstacksz = kstacksz;
	t->kstack = vm_kmalloc(t->kstacksz);
	if (t->kstack == NULL) {
		vm_kfree(t);
		return -ENOMEM;
	}
	hal_memset(t->kstack, 0xba, t->kstacksz);

	t->state = READY;
	t->wakeup = 0;
	t->process = process;
	t->ownWindow = proc_getSchedWindow(process);
	t->schedWindow = t->ownWindow;
	t->parentkstack = NULL;
	t->sigmask = sigmask;
	t->sigpend = 0;
	t->sigwait = 0;
	t->refs = 1;
	t->interruptible = 0;
	t->kernelWindowUpgrade = 0;
	t->exit = 0;
	t->execdata = NULL;
	t->wait = NULL;
	t->locks = NULL;
	t->priorityBase = priority;
	t->priority = priority;
	t->cpuTime = 0;
	t->sysTime = 0;
	t->userTime = 0;
	t->cpuId = 0;
#ifdef CPUTIME_SPLIT_ENABLE
	t->inKernel = 1;
#else
	t->inKernel = (process == NULL) ? 1U : 0U;
#endif
	proc_gettime(&t->readyTime, NULL);
	t->maxWait = 0;
	t->startTime = t->readyTime;
	t->lastTime = t->readyTime;
	t->longjmpctx = NULL;

	if (process != NULL && (process->tls.tdata_sz != 0U || process->tls.tbss_sz != 0U)) {
		err = process_tlsInit(&t->tls, &process->tls, process->mapp);
		if (err != EOK) {
			vm_kfree(t->kstack);
			vm_kfree(t);
			return err;
		}
	}
	else {
		t->tls.tls_base = 0;
		t->tls.tdata_sz = 0;
		t->tls.tbss_sz = 0;
		t->tls.tls_sz = 0;
		t->tls.arm_m_tls = 0;
	}

	if (thread_alloc(t) < 0) {
		if (t->tls.tls_sz != 0U) {
			(void)process_tlsDestroy(&t->tls, process->mapp);
		}
		vm_kfree(t->kstack);
		vm_kfree(t);
		return -ENOMEM;
	}

	if (id != NULL) {
		*id = proc_getTid(t);
	}

	/* Prepare initial stack */
	(void)hal_cpuCreateContext(&t->context, start, t->kstack, t->kstacksz, (stack == NULL) ? NULL : (unsigned char *)stack + stacksz, arg, &t->tls);
	threads_canaryInit(t, stack);

	if (process != NULL) {
		hal_cpuSetCtxGot(t->context, process->got);
		hal_spinlockSet(&threads_common.spinlock, &sc);

		creator = _proc_current();
		if ((creator != NULL) && (creator->process == process) && (creator->exit != 0U)) {
			t->exit = creator->exit;
		}

		LIST_ADD_EX(&process->threads, t, procnext, procprev);
	}
	else {
		hal_spinlockSet(&threads_common.spinlock, &sc);
	}

	trace_eventThreadCreate(t);

	/* Insert thread to scheduler queue */
	_threads_waking(t, _proc_gettimeRaw());
	_readyAdd(t, t->schedWindow);

	hal_spinlockClear(&threads_common.spinlock, &sc);

	return EOK;
}


static priority_t _proc_lockGetPriority(lock_t *lock)
{
	priority_t priority = MAX_PRIO;
	thread_t *thread = lock->queue;

	if (lock->attr.protocol == PH_LOCK_PROTO_PRIOCEILING) {
		return __atomic_load_n(&lock->attr.prioceiling, __ATOMIC_RELAXED);
	}

	if (lock->attr.protocol == PH_LOCK_PROTO_INHERIT && thread != NULL) {
		do {
			if (thread->priority < priority) {
				priority = thread->priority;
			}
			thread = thread->next;
		} while (thread != lock->queue);
	}

	return priority;
}


static priority_t _proc_threadGetLockPriority(thread_t *thread)
{
	priority_t ret, priority = MAX_PRIO;
	lock_t *lock = thread->locks;

	if (lock != NULL) {
		do {
			ret = _proc_lockGetPriority(lock);
			if (ret < priority) {
				priority = ret;
			}
			lock = lock->next;
		} while (lock != thread->locks);
	}

	return priority;
}


static priority_t _proc_threadGetPriority(thread_t *thread)
{
	priority_t ret = _proc_threadGetLockPriority(thread);
	return (ret < thread->priorityBase) ? ret : thread->priorityBase;
}


static int _proc_threadOnReadyList(const thread_t *thread)
{
	unsigned int i;

	if (thread->state != READY) {
		return 0;
	}

	for (i = 0; i < hal_cpuGetCount(); i++) {
		if (thread == threads_common.current[i]) {
			return 0;
		}
	}

	return 1;
}


static void _proc_threadSetPriority(thread_t *thread, priority_t priority)
{
	sched_window_t *window;

	/* Don't allow decreasing the priority below base level */
	if (priority > thread->priorityBase) {
		priority = thread->priorityBase;
	}

	if (_proc_threadOnReadyList(thread) != 0) {
		window = _proc_threadSchedWindow(thread);
		_readyRemove(thread, window);
		thread->priority = priority;
		_readyAdd(thread, window);
	}
	else {
		thread->priority = priority;
	}

	trace_eventThreadPriority(proc_getTid(thread), thread->priority);
}


/* Returns 1 if any thread waiting on a lock held by `thread` belongs to a different sched window */
static unsigned int _proc_threadGetLockKernelWindowUpgrade(thread_t *thread)
{
	size_t ownWindow = proc_getSchedWindowId(thread->process);
	lock_t *lock = thread->locks;
	thread_t *waiter;

	if (lock != NULL) {
		do {
			waiter = lock->queue;
			if (waiter != NULL) {
				do {
					if (proc_getSchedWindowId(waiter->process) != ownWindow) {
						return 1U;
					}
					waiter = waiter->next;
				} while (waiter != lock->queue);
			}
			lock = lock->next;
		} while (lock != thread->locks);
	}

	return 0U;
}


/* Moves thread between its own window and window 0 ready queue. Doesn't reschedule. */
static void _proc_threadSetKernelWindowUpgrade(thread_t *thread, unsigned int kernelWindowUpgrade)
{
	if (thread->kernelWindowUpgrade == kernelWindowUpgrade) {
		return;
	}

	if (_proc_threadOnReadyList(thread) != 0) {
		_readyRemove(thread, _proc_threadSchedWindow(thread));
		thread->kernelWindowUpgrade = kernelWindowUpgrade;
		thread->schedWindow = (kernelWindowUpgrade != 0U) ? &threads_common.window0 : thread->ownWindow;
		_readyAdd(thread, _proc_threadSchedWindow(thread));
	}
	else {
		thread->kernelWindowUpgrade = kernelWindowUpgrade;
		thread->schedWindow = (kernelWindowUpgrade != 0U) ? &threads_common.window0 : thread->ownWindow;
	}
}


/* val == PH_GET_PRIO retrieves t priority only */
int proc_threadPriority(thread_t *t, int val, int *res)
{
	spinlock_ctx_t sc;
	int reschedule = 0, priorityBase;
	priority_t priority;
	partition_t *part = (t->process != NULL) ? t->process->partition : NULL;

	if ((val != PH_GET_PRIO) && ((val < MIN_PRIO) || (val > MAX_PRIO))) {
		return -EINVAL;
	}

	if ((val != PH_GET_PRIO) && (part != NULL) && (val < (int)part->config->minPriority)) {
		return -EPERM;
	}

	if ((val == PH_GET_PRIO) && (res == NULL)) {
		return -EINVAL;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);

	if (val != PH_GET_PRIO) {
		priority = (priority_t)val;

		/*
		 * _proc_threadSetPriority will clamp the priority to priorityBase, so it
		 * must be updated prior to the call
		 */
		t->priorityBase = priority;

		if (priority < t->priority) {
			_proc_threadSetPriority(t, priority);
		}
		else if (priority > t->priority) {
			/* Lower down to the priority inherited from the owned locks at most */
			priority_t effective = _proc_threadGetPriority(t);
			if (effective > t->priority) {
				_proc_threadSetPriority(t, effective);

				if (t == _proc_current()) {
					/* Trigger immediate rescheduling if the task has lowered its priority */
					reschedule = 1;
				}
			}
		}
		else {
			/* No action required */
		}
	}

	priorityBase = (int)t->priorityBase;
	priority = t->priority;

	if (reschedule != 0) {
		(void)hal_cpuReschedule(&threads_common.spinlock, &sc);
	}
	else {
		(void)hal_spinlockClear(&threads_common.spinlock, &sc);
	}

	if (res != NULL) {
		*res = priorityBase;
	}

	trace_eventThreadPriority(proc_getTid(t), priority);

	return EOK;
}


static void _thread_interrupt(thread_t *t)
{
	_proc_threadDequeue(t);
	hal_cpuSetReturnValue(t->context, (void *)-EINTR);
}


__attribute__((noreturn)) void proc_threadEnd(void)
{
	thread_t *t;
	int cpu;
	spinlock_ctx_t sc;

	(void)hal_spinlockSet(&threads_common.spinlock, &sc);

	cpu = (int)hal_cpuGetID();
	t = threads_common.current[cpu];
	_threads_cpuTimeCharge(t, hal_timerGetUs());
	threads_common.current[cpu] = NULL;
	t->state = GHOST;
	LIST_ADD(&threads_common.ghosts, t);
	(void)_proc_threadWakeup(&threads_common.reaper);

	(void)hal_cpuReschedule(&threads_common.spinlock, &sc);

	__builtin_unreachable();
}


static void _proc_threadExit(thread_t *t)
{
	t->exit = THREAD_END;
	if (t->interruptible != 0U) {
		_thread_interrupt(t);
	}
}


void proc_threadDestroy(thread_t *t)
{
	spinlock_ctx_t sc;
	if (t != NULL) {
		hal_spinlockSet(&threads_common.spinlock, &sc);
		_proc_threadExit(t);
		hal_spinlockClear(&threads_common.spinlock, &sc);
	}
}


static void _proc_threadsDestroy(thread_t **threads, const thread_t *except)
{
	thread_t *t;

	t = *threads;
	if (t != NULL) {
		do {
			if (t != except) {
				_proc_threadExit(t);
			}
			/* parasoft-suppress-next-line MISRAC2012-DIR_4_1 "procnext is never NULL, and *threads is checked earlier" */
			t = t->procnext;
		} while (t != *threads);
	}
}


void proc_threadsDestroy(thread_t **threads, const thread_t *except)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	_proc_threadsDestroy(threads, except);
	hal_spinlockClear(&threads_common.spinlock, &sc);
}


void proc_reap(void)
{
	thread_t *ghost;
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	while (threads_common.ghosts == NULL) {
		(void)_proc_threadWait(&threads_common.reaper, 0, &sc);
	}
	ghost = threads_common.ghosts;
	LIST_REMOVE(&threads_common.ghosts, ghost);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	threads_put(ghost);
}


void proc_kill(process_t *proc)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	_proc_threadsDestroy(&proc->threads, NULL);
	hal_spinlockClear(&threads_common.spinlock, &sc);
}


void proc_changeMap(process_t *proc, vm_map_t *map, vm_map_t *imap, pmap_t *pmap)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	proc->mapp = map;
	proc->pmapp = pmap;
	proc->imapp = imap;
	hal_spinlockClear(&threads_common.spinlock, &sc);
}


/*
 * Sleeping and waiting
 */

static void _proc_threadDequeueAt(thread_t *t, time_t now)
{
	unsigned int i;

	if (t->state == GHOST) {
		return;
	}

	_threads_waking(t, now);

	if (t->wait != NULL) {
		LIST_REMOVE(t->wait, t);
	}

	if (t->wakeup != 0) {
		lib_rbRemove(&t->ownWindow->sleeping, &t->sleeplinkage);
	}

	t->wakeup = 0;
	t->wait = NULL;
	t->state = READY;
	t->interruptible = 0;

	/* MOD */
	for (i = 0; i < hal_cpuGetCount(); i++) {
		if (t == threads_common.current[i]) {
			break;
		}
	}

	if (i == hal_cpuGetCount()) {
		_readyAdd(t, _proc_threadSchedWindow(t));
	}
}


static void _proc_threadDequeue(thread_t *t)
{
	if (t->state != GHOST) {
		_proc_threadDequeueAt(t, _proc_gettimeRaw());
	}
}


static void _proc_threadEnqueue(thread_t **queue, time_t timeout, u8 interruptible)
{
	thread_t *current;

	if (*queue == wakeupPending) {
		(*queue) = NULL;
		return;
	}

	current = _proc_current();

	LIST_ADD(queue, current);

	current->state = SLEEP;
	current->wakeup = 0;
	current->wait = queue;
	current->interruptible = interruptible & 0x1U;

	if (timeout != 0) {
		_threads_sleepingInsert(current, timeout);
	}

	_threads_enqueued(current);
}


static int _proc_threadWait(thread_t **queue, time_t timeout, spinlock_ctx_t *scp)
{
	int err;

	_proc_threadEnqueue(queue, timeout, 0);

	if (*queue == NULL) {
		return EOK;
	}

	err = hal_cpuReschedule(&threads_common.spinlock, scp);
	(void)hal_spinlockSet(&threads_common.spinlock, scp);

	return err;
}


static int _proc_threadSleepAbs(time_t abs, time_t now, spinlock_ctx_t *sc)
{
	thread_t *current;

	/* `now` has been sampled by the caller just before */
	SCHEDPROF_STAMP(tSleep);
	SCHEDPROF_STAMP(tStaleNow);
	SCHEDPROF_CNT(sc_sleep);

	/* Handle usleep(0) (yield) */
	if (abs > now) {
		current = _proc_current();

		current->state = SLEEP;
		current->wait = NULL;
		current->interruptible = 1;

		_threads_sleepingInsert(current, abs);

		_threads_enqueued(current);
	}

	SCHEDPROF_SINCE(sp_sleepPath, tSleep);
	return hal_cpuReschedule(&threads_common.spinlock, sc);
}


static int _proc_threadSleep(time_t us, time_t now, spinlock_ctx_t *sc)
{
	return _proc_threadSleepAbs((TIME_T_MAX - now < us) ? TIME_T_MAX : (now + us), now, sc);
}


int proc_threadSleep(time_t us)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (us == 0) {
		/* Yield - nothing to sleep, so no need for the clock (abs <= now) */
		return _proc_threadSleepAbs(0, 0, &sc);
	}
	return _proc_threadSleep(us, _proc_gettimeRaw(), &sc);
}


int proc_threadNanoSleep(time_t *sec, long int *nsec, int clockid, int absolute)
{
	time_t us, nsus, abstime, start, stop, elapsed, unslept;
	int err;
	spinlock_ctx_t sc;

	if ((*sec < 0) || ((*nsec) < 0) || ((*nsec) >= (1000 * 1000 * 1000))) {
		return -EINVAL;
	}

	if ((clockid != PH_CLOCK_REALTIME) && (clockid != PH_CLOCK_MONOTONIC)) {
		return -EINVAL;
	}

	nsus = ((time_t)(*nsec) + 999LL) / 1000LL;

	if ((*sec) > ((TIME_T_MAX - nsus) / (1000LL * 1000LL))) {
		us = TIME_T_MAX;
	}
	else {
		us = ((*sec) * 1000LL * 1000LL) + nsus;
	}

	if (absolute != 0) {
		/*
		 * TODO: re-arm absolute PH_CLOCK_REALTIME sleep on concurrent proc_settime().
		 * Requires changes to the timer tree.
		 */
		err = proc_clockTimeoutToAbsTime(clockid, us, &abstime);
		if ((err < 0) && (err != -ETIME)) {
			return err;
		}
		if (err == -ETIME) {
			abstime = 0;
		}

		hal_spinlockSet(&threads_common.spinlock, &sc);
		err = _proc_threadSleepAbs(abstime, _proc_gettimeRaw(), &sc);
	}
	else if (us == 0) {
		/*
		 * Yield (usleep(0), nanosleep() with zero time) - nothing to sleep, so no need for the
		 * clock (abs <= now). Nothing is left unslept on -EINTR, *sec and *nsec are already 0.
		 */
		hal_spinlockSet(&threads_common.spinlock, &sc);
		err = _proc_threadSleepAbs(0, 0, &sc);
	}
	else {
		hal_spinlockSet(&threads_common.spinlock, &sc);

		start = _proc_gettimeRaw();

		err = _proc_threadSleep(us, start, &sc);
		if (err == -EINTR) {
			proc_gettime(&stop, NULL);
			elapsed = stop - start;
			if (us > elapsed) {
				unslept = us - elapsed;
				*sec = unslept / (1000 * 1000);
				*nsec = (long int)(unslept % (1000 * 1000)) * 1000;
			}
			else {
				*sec = 0;
				*nsec = 0;
			}
		}
	}

	return (err == -ETIME) ? EOK : err;
}


static int proc_threadWaitEx(thread_t **queue, spinlock_t *spinlock, time_t timeout, u32 flags, spinlock_ctx_t *scp)
{
	int err;
	thread_t *thread;
	spinlock_ctx_t tsc;
	spinlock_ctx_t *rescheduleScp = (scp == NULL) ? &tsc : scp;

	LIB_ASSERT((spinlock == NULL) == (scp == NULL), "spinlock and scp must both be NULL or both be non-NULL");

	hal_spinlockSet(&threads_common.spinlock, &tsc);

	thread = _proc_current();

	if ((flags & THREAD_WAIT_INTERRUPTIBLE) != 0U) {
		err = _threads_checkSignal(thread, thread->process);
		if ((err != 0) || (thread->exit != 0U)) {
			/* Waiting in this state can lead to becoming a hanging zombie or leaking signal interrupt */
			hal_spinlockClear(&threads_common.spinlock, &tsc);
			return -EINTR;
		}
	}

	if (((flags & THREAD_WAIT_EXCLUSIVE) != 0U) && (*queue != NULL) && (*queue != wakeupPending)) {
		hal_spinlockClear(&threads_common.spinlock, &tsc);
		return -EBUSY;
	}

	_proc_threadEnqueue(queue, timeout, ((flags & THREAD_WAIT_INTERRUPTIBLE) != 0U) ? 1U : 0U);

	if (*queue == NULL) {
		hal_spinlockClear(&threads_common.spinlock, &tsc);
		return EOK;
	}

	if (spinlock != NULL) {
		/* tsc and scp are swapped intentionally, we need to enable interrupts */
		hal_spinlockClear(spinlock, &tsc);
	}
	err = hal_cpuReschedule(&threads_common.spinlock, rescheduleScp);
	if (spinlock != NULL) {
		hal_spinlockSet(spinlock, scp);
	}

	return err;
}


int proc_threadWait(thread_t **queue, spinlock_t *spinlock, time_t timeout, spinlock_ctx_t *scp)
{
	return proc_threadWaitEx(queue, spinlock, timeout, 0U, scp);
}


int proc_threadWaitInterruptible(thread_t **queue, spinlock_t *spinlock, time_t timeout, spinlock_ctx_t *scp)
{
	return proc_threadWaitEx(queue, spinlock, timeout, THREAD_WAIT_INTERRUPTIBLE, scp);
}


int proc_threadWaitExclusive(thread_t **queue, time_t timeout)
{
	return proc_threadWaitEx(queue, NULL, timeout, THREAD_WAIT_INTERRUPTIBLE | THREAD_WAIT_EXCLUSIVE, NULL);
}


static int _proc_threadWakeup(thread_t **queue)
{
	int ret = 1;

	if ((*queue != NULL) && (*queue != wakeupPending)) {
		_proc_threadDequeue(*queue);
	}
	else {
		*queue = wakeupPending;
		ret = 0;
	}

	return ret;
}


int proc_threadWakeup(thread_t **queue)
{
	int ret = 0;
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	ret = _proc_threadWakeup(queue);
	hal_spinlockClear(&threads_common.spinlock, &sc);
	return ret;
}


static int _proc_threadBroadcast(thread_t **queue)
{
	int ret = 0;

	do {
		ret += _proc_threadWakeup(queue);
	} while ((*queue != NULL) && (*queue != wakeupPending));

	return ret;
}


int proc_threadBroadcast(thread_t **queue)
{
	int ret = 0;
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	ret = _proc_threadBroadcast(queue);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return ret;
}


void proc_threadWakeupYield(thread_t **queue)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (_proc_threadWakeup(queue) != 0) {
		(void)hal_cpuReschedule(&threads_common.spinlock, &sc);
	}
	else {
		hal_spinlockClear(&threads_common.spinlock, &sc);
	}
}


void proc_threadBroadcastYield(thread_t **queue)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (_proc_threadBroadcast(queue) != 0) {
		(void)hal_cpuReschedule(&threads_common.spinlock, &sc);
	}
	else {
		hal_spinlockClear(&threads_common.spinlock, &sc);
	}
}


int proc_join(int tid, time_t timeout)
{
	int err = EOK, found = 0, id = 0;
	thread_t *current;
	process_t *process;
	thread_t *ghost, *firstGhost;
	spinlock_ctx_t sc;
	time_t now, abstimeout;

	if (timeout < 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);

	now = _proc_gettimeRaw();
	current = _proc_current();
	if (proc_getTid(current) == tid) {
		hal_spinlockClear(&threads_common.spinlock, &sc);
		return -EDEADLK;
	}

	process = current->process;
	ghost = process->ghosts;
	firstGhost = process->ghosts;

	abstimeout = (timeout == 0) ? 0 : now + timeout;

	if (tid >= 0) {
		do {
			if (firstGhost != NULL) {
				do {
					if (proc_getTid(ghost) == tid) {
						found = 1;
						break;
					}
					else {
						ghost = ghost->procnext;
					}
				} while (ghost != NULL && ghost != firstGhost);
			}
			if (found == 1) {
				break;
			}
			else {
				err = _proc_threadWait(&process->reaper, abstimeout, &sc);
				if (err == 0) {
					firstGhost = process->ghosts;
					ghost = firstGhost;
				}
			}
		} while (err != -ETIME && err != -EINTR);

		/* the loop could have ended without a match (e.g. on timeout) with
		 * ghost still pointing to a list element - don't reap it */
		if (found == 0) {
			ghost = NULL;
		}
	}
	else {
		/* compatibility with existing code */
		while (process->ghosts == NULL) {
			err = _proc_threadWait(&process->reaper, abstimeout, &sc);
			if (err == -EINTR || err == -ETIME) {
				break;
			}
		}
		ghost = process->ghosts;
	}

	if (ghost != NULL) {
		LIST_REMOVE_EX(&process->ghosts, ghost, procnext, procprev);
		id = proc_getTid(ghost);
	}
	hal_spinlockClear(&threads_common.spinlock, &sc);

	if ((ghost != NULL) && (ghost->tls.tls_sz != 0U)) {
		(void)process_tlsDestroy(&ghost->tls, process->mapp);
	}

	vm_kfree(ghost);
	return err < 0 ? err : id;
}


void proc_gettime(time_t *raw, time_t *offs)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (raw != NULL) {
		(*raw) = _proc_gettimeRaw();
	}
	if (offs != NULL) {
		(*offs) = threads_common.utcoffs;
	}
	hal_spinlockClear(&threads_common.spinlock, &sc);
}


int proc_settime(time_t offs)
{
	spinlock_ctx_t sc;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	threads_common.utcoffs = offs;
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return EOK;
}


static time_t _proc_nextWakeup(void)
{
	thread_t **windowReady;
	unsigned int i;
	time_t now, timeToWindow, delayed, cycleStart;
	time_t wakeup = NO_WAKEUP;
	unsigned int actWindowIdx, window;
	size_t windowIdx;
	sched_cpu_t *cpu = &threads_common.cpus[hal_cpuGetID()];
	syspage_sched_cycle_t *cycle = cpu->cycle;

	now = _proc_gettimeRaw();

	if (cpu->bgWindow->sleepMin != NO_WAKEUP) {
		wakeup = cpu->bgWindow->sleepMin - now;
		if (wakeup <= 0) {
			wakeup = 1;
		}
	}

	if (threads_nonBackroundSchedWindows(cycle) == 0) {
		return wakeup;
	}

	cycleStart = now - (now % threads_schedWindowsCycleDuration(cycle));
	timeToWindow = cycleStart;
	for (actWindowIdx = 0; now % threads_schedWindowsCycleDuration(cycle) >= cycle->windows[actWindowIdx].stop; actWindowIdx++) {
		timeToWindow = cycleStart + cycle->windows[actWindowIdx].stop;
	}

	windowIdx = actWindowIdx;
	do {
		window = cycle->windows[windowIdx].id;

		if ((wakeup != NO_WAKEUP) && (timeToWindow >= wakeup)) {
			break;
		}

		/* check if there's anything to schedule */
		windowReady = threads_common.windows[window]->ready;
		for (i = 0; i <= MAX_PRIO; ++i) {
			if (windowReady[i] != NULL) {
				wakeup = timeToWindow;
				break;
			}
		}

		/* check first wakeup in this window */
		if (threads_common.windows[window]->sleepMin != NO_WAKEUP) {
			delayed = threads_common.windows[window]->sleepMin - now;
			if (delayed < timeToWindow) {
				delayed = timeToWindow;
			}
			if (delayed < 0) {
				delayed = 1;
			}

			if ((wakeup == NO_WAKEUP) || (delayed < wakeup)) {
				wakeup = delayed;
			}
		}

		timeToWindow = cycleStart + cycle->windows[windowIdx].stop;
		windowIdx = (windowIdx + 1U) % cycle->len;
	} while (windowIdx != actWindowIdx);

	return wakeup;
}


/*
 * Signals
 */


static int threads_sigmutable(int sig)
{
	switch (sig) {
		/* POSIX: SIGKILL and SIGSTOP cannot be caught or ignored */
		case SIGKILL:
		case SIGSTOP:
		case SIGCANCEL: /* Custom Phoenix-RTOS thread-termination signal designed as immutable */
		case SIGNULL:   /* Not a real signal: helper value for access testing */
			return 0;
		default:
			return ((sig < 0) || (sig >= NSIG_TOTAL)) ? 0 : 1;
	}
}


static int threads_sigdefaultIgnored(int sig)
{
	switch (sig) {
		case SIGURG:
		case SIGCHLD:
		case SIGWINCH:
		case SIGINFO:
			return 1;
		default:
			return 0;
	}
}


static void _threads_sigdiscard(process_t *process, int sig)
{
	unsigned int sigbit;
	thread_t *thread = process->threads;

	LIB_ASSERT((sig > 0) && (sig < NSIG), "invalid signal %d", sig);

	sigbit = (unsigned int)1U << (unsigned int)sig;
	process->sigpend &= ~sigbit;

	if (thread != NULL) {
		do {
			thread->sigpend &= ~sigbit;
			thread = thread->procnext;
		} while (thread != process->threads);
	}
}


static int _threads_sigdefault(process_t *process, thread_t *thread, int sig)
{
	switch (sig) {
		case SIGHUP:
		case SIGINT:
		case SIGQUIT:
		case SIGILL:
		case SIGTRAP:
		case SIGABRT: /* And SIGIOT */
		case SIGEMT:
		case SIGFPE:
		case SIGBUS:
		case SIGSEGV:
		case SIGSYS:
		case SIGPIPE:
		case SIGALRM:
		case SIGTERM:
		case SIGIO:
		case SIGXCPU:
		case SIGXFSZ:
		case SIGVTALRM:
		case SIGPROF:
		case SIGUSR1:
		case SIGUSR2:
		case SIGKILL:
			process->exit = sig * (int)(1UL << 8U);
			_proc_threadsDestroy(&process->threads, NULL);
			return SIGNAL_TERMINATE;

		case SIGURG:
		case SIGCHLD:
		case SIGWINCH:
		case SIGINFO:
		case SIGCONT: /* TODO: Continue process. */
		case SIGTSTP: /* TODO: Stop process. */
		case SIGTTIN: /* TODO: Stop process. */
		case SIGTTOU: /* TODO: Stop process. */
		case SIGSTOP: /* TODO: Stop process. */
		case SIGNULL:
			return SIGNAL_IGNORE;

		case SIGCANCEL:
			if (thread != NULL) {
				_proc_threadExit(thread);
			}
			return SIGNAL_TERMINATE_THREAD;

		default:
			return -EINVAL;
	}
}


static int _threads_sigwaiting(const thread_t *thread, u32 sigbit)
{
	return (((thread->sigwait & sigbit) != 0U) && (thread->state == SLEEP)) ? 1 : 0;
}


int threads_sigpost(process_t *process, thread_t *thread, int sig)
{
	u32 sigbit;
	spinlock_ctx_t sc;
	int performedAction = -1;
	partition_t *part = proc_current()->process == NULL ? NULL : proc_current()->process->partition;

	LIB_ASSERT((thread == NULL) || (process == thread->process), "Sigpost to thread with mismatched process");

	if ((part != NULL) && (part != process->partition)) {
		return -ESRCH;
	}

	/* Disable "killing" kernel threads */
	if (((thread != NULL) && (thread->process == NULL)) || (process->mapp == NULL)) {
		return -EPERM;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);

	if ((sig < 0) || (sig >= NSIG_TOTAL)) {
		hal_spinlockClear(&threads_common.spinlock, &sc);
		return -EINVAL;
	}

	if (sig == SIGCANCEL || sig == SIGNULL) {
		(void)_threads_sigdefault(process, thread, sig);
		hal_spinlockClear(&threads_common.spinlock, &sc);
		return EOK;
	}

	/* parasoft-suppress-next-line MISRAC2012-RULE_11_1-a "POSIX compliant definition" */
	if ((process->sigactions != NULL) && (process->sigactions[sig - 1].sa_handler == SIG_IGN)) {
		hal_spinlockClear(&threads_common.spinlock, &sc);
		return EOK;
	}

	sigbit = (u32)1U << (unsigned int)sig;

	if (thread != NULL) {
		thread->sigpend |= sigbit;
	}
	else {
		process->sigpend |= sigbit;
		thread = process->threads;

		if (thread != NULL) {
			do {
				if (((sigbit & ~thread->sigmask) != 0U) || (_threads_sigwaiting(thread, sigbit) != 0)) {
					break;
				}
				thread = thread->procnext;
			} while (thread != process->threads);
		}
		else {
			/* Case for process without any theads
			 * Might happen during small window between last
			 * thread destroy and process destroy. This process
			 * will end anyway, no point in delivering the signal */
			hal_spinlockClear(&threads_common.spinlock, &sc);
			return -ESRCH;
		}
	}

	if ((sigbit & ~thread->sigmask) != 0U) {
		if ((process->sigactions == NULL) || (process->sigactions[sig - 1].sa_handler == SIG_DFL)) {
			performedAction = _threads_sigdefault(process, thread, sig);
			thread->sigpend &= ~sigbit;
			process->sigpend &= ~sigbit;
		}

		if ((performedAction != SIGNAL_IGNORE) && (thread->interruptible != 0U)) {
			_thread_interrupt(thread);
		}
	}
	else if (_threads_sigwaiting(thread, sigbit) != 0) {
		_thread_interrupt(thread);
	}
	else {
		/* No action required */
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);

	return EOK;
}


/* With installed handler returns signal number or -EINTR for a terminating signal */
static int _threads_checkSignal(thread_t *selected, process_t *proc)
{
#ifndef KERNEL_SIGNALS_DISABLE

	unsigned int deliveryMask, curSig;
	sighandler_t handler;
	int defaultAction;

	if ((proc == NULL) || (proc->mapp == NULL)) {
		return 0;
	}

	deliveryMask = (selected->sigpend | proc->sigpend) & ~selected->sigmask;
	while (deliveryMask != 0U) {
		curSig = hal_cpuGetFirstBit(deliveryMask);
		if ((curSig < 1U) || (curSig >= (unsigned int)NSIG)) {
			/* Skip invalid signal number */
			selected->sigpend &= ~(u32)(1UL << curSig);
			proc->sigpend &= ~(u32)(1UL << curSig);
			deliveryMask &= ~(u32)(1UL << curSig);
			continue;
		}
		handler = (proc->sigactions == NULL) ? SIG_DFL : proc->sigactions[curSig - 1U].sa_handler;

		if (handler == SIG_DFL) {
			defaultAction = _threads_sigdefault(proc, selected, (int)curSig);
		}
		else {
			defaultAction = -1;
		}

		if ((defaultAction == SIGNAL_TERMINATE) || (defaultAction == SIGNAL_TERMINATE_THREAD)) {
			return -EINTR;
		}

		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1-a "POSIX compliant definition" */
		if ((handler == SIG_IGN) || (defaultAction == SIGNAL_IGNORE) || (defaultAction == -EINVAL)) {
			selected->sigpend &= ~(u32)(1UL << curSig);
			proc->sigpend &= ~(u32)(1UL << curSig);

			/* Check for other signals */
			deliveryMask &= ~(u32)(1UL << curSig);
			continue;
		}
		return (int)curSig;
	}

#endif

	return 0;
}


static int _threads_trySignalDeliver(thread_t *selected, process_t *proc, cpu_context_t *signalCtx, unsigned int oldmask, const int src)
{
	unsigned int curSig;
	int ret;
	sighandler_t handler;
	ret = _threads_checkSignal(selected, proc);
	if (ret > 0) {
		curSig = (unsigned int)ret;
		handler = proc->sigactions[curSig - 1U].sa_handler;
		if (hal_cpuPushSignal(selected->kstack + selected->kstacksz, proc->sigtrampoline, handler, signalCtx, (int)curSig, oldmask, src) == 0) {
			selected->sigpend &= ~(u32)(1UL << curSig);
			proc->sigpend &= ~(u32)(1UL << curSig);

			/* POSIX: sa_mask should be ORed with current process signal mask */
			selected->sigmask |= proc->sigactions[curSig - 1U].sa_mask;
			if (((unsigned int)proc->sigactions[curSig - 1U].sa_flags & SA_NODEFER) == 0U) {
				selected->sigmask |= (u32)(1UL << curSig);
			}
			/* TODO: Handle other sa_flags */

			return 0;
		}
		else {
			return -1;
		}
	}

	return -1;
}


static void _threads_setSigmask(thread_t *thread, unsigned int sigmask)
{
	/*
	 * POSIX: It is not possible to block those signals which cannot be ignored.
	 * This shall be enforced by the system without causing an error to be indicated.
	 */
	sigmask &= ~(u32)((1UL << SIGKILL) | (1UL << SIGSTOP));
	thread->sigmask = sigmask;
}


void threads_setSigmask(thread_t *thread, unsigned int sigmask)
{
	spinlock_ctx_t sc;
	/* Update sigmask under spinlock to avoid terminating signals delivery races with sigpost */
	hal_spinlockSet(&threads_common.spinlock, &sc);
	_threads_setSigmask(thread, sigmask);
	hal_spinlockClear(&threads_common.spinlock, &sc);
}


int threads_setSigaction(int sig, sigtrampolineFn_t trampoline, const struct sigaction *act, struct sigaction *old)
{
	process_t *process;
	struct sigaction *sa = NULL;
	spinlock_ctx_t sc;

	/* Early return to avoid out-of-bounds process->sigactions access on incorrect/unmodifiable signals */
	if ((sig <= 0) || (sig >= NSIG)) {
		return -EINVAL;
	}

	if ((act != NULL) && (threads_sigmutable(sig) == 0)) {
		return -EINVAL;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);
	process = _proc_current()->process;

	/* allocate sigactions array if required */
	if ((act != NULL) && (process->sigactions == NULL) && (act->sa_handler != SIG_DFL)) {
		hal_spinlockClear(&threads_common.spinlock, &sc);
		sa = vm_kmalloc(sizeof(struct sigaction) * (size_t)(NSIG - 1));
		if (sa == NULL) {
			return -ENOMEM;
		}

		hal_memset(sa, 0, sizeof(struct sigaction) * (size_t)(NSIG - 1));

		hal_spinlockSet(&threads_common.spinlock, &sc);
		/* for a running process this array should never get freed, but allocation race can happen here */
		if (process->sigactions == NULL) {
			process->sigactions = sa;
			sa = NULL;
		}
	}

	if (old != NULL) {
		/* sigactions can be null if act.sa_handler == SIG_DFL */
		if (process->sigactions == NULL) {
			old->sa_handler = SIG_DFL;
			old->sa_flags = 0;
			old->sa_mask = 0;
		}
		else {
			hal_memcpy(old, &process->sigactions[sig - 1], sizeof(struct sigaction));
		}
	}

	/* sigactions can be null if act.sa_handler == SIG_DFL */
	if ((act != NULL) && (process->sigactions != NULL)) {
		hal_memcpy(&process->sigactions[sig - 1], act, sizeof(struct sigaction));
		/* POSIX: It is not possible to block those signals which cannot be ignored. */
		process->sigactions[sig - 1].sa_mask &= ~(u32)((1UL << SIGKILL) | (1UL << SIGSTOP));
	}

	/* POSIX: setting SIG_IGN, or SIG_DFL when the default action is to ignore, discards the pending signal even if blocked */
	/* parasoft-suppress-next-line MISRAC2012-RULE_11_1-a "POSIX compliant definition" */
	if ((act != NULL) && ((act->sa_handler == SIG_IGN) || ((act->sa_handler == SIG_DFL) && (threads_sigdefaultIgnored(sig) != 0)))) {
		_threads_sigdiscard(process, sig);
	}

	if (trampoline != NULL) {
		process->sigtrampoline = trampoline;
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);
	if (sa != NULL) {
		vm_kfree(sa);
	}
	return 0;
}


int proc_cloneSigactions(process_t *parent, process_t *child)
{
	spinlock_ctx_t sc;
	int i;

	/* In case of one of parent threads is updating signal handlers */
	hal_spinlockSet(&threads_common.spinlock, &sc);

	if (parent->sigactions != NULL) {
		for (i = 1; i < NSIG; ++i) {
			if (parent->sigactions[i - 1].sa_handler == SIG_DFL) {
				continue;
			}

			hal_spinlockClear(&threads_common.spinlock, &sc);
			child->sigactions = vm_kmalloc(sizeof(struct sigaction) * (size_t)(NSIG - 1));
			if (child->sigactions == NULL) {
				return -ENOMEM;
			}

			/* For a running process sigactions should never get freed */
			hal_spinlockSet(&threads_common.spinlock, &sc);
			hal_memcpy(child->sigactions, parent->sigactions, sizeof(struct sigaction) * (size_t)(NSIG - 1));
			break;
		}
	}

	child->sigtrampoline = parent->sigtrampoline;

	hal_spinlockClear(&threads_common.spinlock, &sc);
	return 0;
}


void proc_resetExecSigactions(void)
{
	spinlock_ctx_t sc;
	thread_t *current;
	int i, keep = 0;
	struct sigaction *sa = NULL;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	current = _proc_current();
	if (current->process->sigactions != NULL) {
		keep = 0;
		for (i = 1; i < NSIG; ++i) {
			/* parasoft-suppress-next-line MISRAC2012-RULE_11_1-a "POSIX compliant definition" */
			if (current->process->sigactions[i - 1].sa_handler == SIG_IGN) {
				keep = 1;
			}
			else {
				current->process->sigactions[i - 1].sa_handler = SIG_DFL;
			}
		}
		if (keep == 0) {
			sa = current->process->sigactions;
			current->process->sigactions = NULL;
		}
	}

	current->process->sigtrampoline = NULL;

	hal_spinlockClear(&threads_common.spinlock, &sc);

	if (keep == 0) {
		vm_kfree(sa);
	}
}


void threads_setupUserReturn(void *retval, cpu_context_t *ctx)
{
	spinlock_ctx_t sc;
	cpu_context_t *signalCtx;
	void *f;
	void *kstackTop;
	thread_t *thread;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	thread = _proc_current();

	kstackTop = thread->kstack + thread->kstacksz;
	signalCtx = (void *)((char *)hal_cpuGetUserSP(ctx) - sizeof(*signalCtx));
	hal_cpuSetReturnValue(ctx, retval);

	if (_threads_trySignalDeliver(thread, thread->process, signalCtx, thread->sigmask, SIG_SRC_SCALL) == 0) {
		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "f is passed to function hal_jmp which need void * type" */
		f = thread->process->sigtrampoline;
		_threads_cpuTimeMode(thread, 0);
		hal_spinlockClear(&threads_common.spinlock, &sc);
		hal_jmp(f, kstackTop, hal_cpuGetUserSP(signalCtx), 0, NULL);
		/* no return */
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);
}


unsigned int threads_sigpending(void)
{
	thread_t *thread;
	spinlock_ctx_t sc;
	unsigned int pending;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	thread = _proc_current();
	pending = (thread->sigpend | thread->process->sigpend) & thread->sigmask;
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return pending;
}


int threads_sigsuspend(unsigned int mask)
{
	thread_t *thread;
	spinlock_ctx_t sc;
	cpu_context_t *ctx, *signalCtx;
	void *kstackTop, *f;
	unsigned int oldmask;


	/* changing sigmask and sleep shall be atomic - do it under lock (sigpost is done also under threads_common.spinlock) */
	hal_spinlockSet(&threads_common.spinlock, &sc);
	thread = _proc_current();

	/* setup syscall return value - sigsuspend always returns -EINTR */
	kstackTop = thread->kstack + thread->kstacksz;
	ctx = kstackTop - sizeof(*ctx);
	signalCtx = (void *)((char *)hal_cpuGetUserSP(ctx) - sizeof(*signalCtx));
	hal_cpuSetReturnValue(ctx, (void *)-EINTR);

	oldmask = thread->sigmask;
	_threads_setSigmask(thread, mask);

	/* check for pending signals before sleep - with the new mask */
	if (_threads_trySignalDeliver(thread, thread->process, signalCtx, oldmask, SIG_SRC_SCALL) == 0) {
		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "f is passed to function hal_jmp which need void * type" */
		f = thread->process->sigtrampoline;
		_threads_cpuTimeMode(thread, 0);
		hal_spinlockClear(&threads_common.spinlock, &sc);
		hal_jmp(f, kstackTop, hal_cpuGetUserSP(signalCtx), 0, NULL);
		/* no return */
	}

	/* check if thread wasn't killed by signal */
	if (thread->exit != 0U) {
		hal_spinlockClear(&threads_common.spinlock, &sc);
		proc_threadEnd();
		/* no return */
	}

	/* Sleep forever (atomic lock release), interruptible */
	thread_t *tqueue = NULL;
	_proc_threadEnqueue(&tqueue, 0, 1);
	(void)hal_cpuReschedule(&threads_common.spinlock, &sc);
	/* after wakeup */

	/* check for pending signals before restoring the old mask */
	hal_spinlockSet(&threads_common.spinlock, &sc);
	if (_threads_trySignalDeliver(thread, thread->process, signalCtx, oldmask, SIG_SRC_SCALL) == 0) {
		/* parasoft-suppress-next-line MISRAC2012-RULE_11_1 "f is passed to function hal_jmp which need void * type" */
		f = thread->process->sigtrampoline;
		_threads_cpuTimeMode(thread, 0);
		hal_spinlockClear(&threads_common.spinlock, &sc);
		hal_jmp(f, kstackTop, hal_cpuGetUserSP(signalCtx), 0, NULL);
		/* no return */
	}

	/* interrupted by signal but no sighandler installed */
	_threads_setSigmask(thread, oldmask);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	/* sigsuspend always exits with -EINTR */
	return -EINTR;
}


int threads_sigwait(unsigned int set, const time_t *timeout)
{
	thread_t *thread, *tqueue;
	spinlock_ctx_t sc;
	unsigned int pending, sigbit;
	time_t reltime = 0, abstime = 0;
	int ret, sig, err = EOK;

	set &= ~(u32)((1UL << SIGNULL) | (1UL << SIGKILL) | (1UL << SIGSTOP));

	if (timeout != NULL) {
		reltime = *timeout;
		err = proc_clockTimeoutToAbsTime(PH_CLOCK_RELATIVE, reltime, &abstime);
		if (err < 0) {
			return err;
		}
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);
	thread = _proc_current();

	for (;;) {
		pending = (thread->sigpend | thread->process->sigpend) & set;
		if (pending != 0U) {
			ret = (int)hal_cpuGetFirstBit(pending);
			sigbit = (u32)1U << (unsigned int)ret;
			if ((thread->sigpend & sigbit) != 0U) {
				thread->sigpend &= ~sigbit;
			}
			else {
				thread->process->sigpend &= ~sigbit;
			}
			break;
		}

		sig = _threads_checkSignal(thread, thread->process);
		if ((sig != 0) || (thread->exit != 0U)) {
			ret = -EINTR;
			break;
		}

		if (((timeout != NULL) && (reltime == 0)) || (err == -ETIME)) {
			ret = -EAGAIN;
			break;
		}

		thread->sigwait = set;
		tqueue = NULL;
		_proc_threadEnqueue(&tqueue, abstime, 1);
		err = hal_cpuReschedule(&threads_common.spinlock, &sc);
		hal_spinlockSet(&threads_common.spinlock, &sc);
		thread->sigwait = 0U;
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);

	return ret;
}


/*
 * Locks
 */


static int _proc_lockUnlock(lock_t *lock, int doForceUnlock);


static int _proc_lockObtained(thread_t *current, lock_t *lock)
{
	lock->owner = current;
	lock->depth = 1;

	if (lock->attr.robust == PH_LOCK_ROBUST) {
		if (lock->consistency == LOCK_INCONSISTENT) {
			return -EOWNERDEAD;
		}

		if (lock->consistency == LOCK_NOT_RECOVERABLE) {
			/* Lock was handed off to us while unrecoverable, give it back */
			(void)_proc_lockUnlock(lock, UNLOCK_TRY);
			return -ENOTRECOVERABLE;
		}
	}

	return EOK;
}


/* Assumes `lock->spinlock` and `threads_common.spinlock` are set. */
static int _proc_lockTryRaw(thread_t *current, lock_t *lock)
{
	if (lock->attr.robust == PH_LOCK_ROBUST && lock->consistency == LOCK_NOT_RECOVERABLE) {
		return -ENOTRECOVERABLE;
	}

	if (lock->owner != NULL) {
		if ((lock->attr.type == PH_LOCK_RECURSIVE) && (lock->owner == current)) {
			/* parasoft-suppress-next-line MISRAC2012-RULE_14_3-ac "False-positive - checking for overflow this way is defined in the standard" */
			if (lock->depth + 1U == 0U) {
				/* recursive lock locked too many times */
				return -EAGAIN;
			}

			lock->depth++;
			return EOK;
		}
		else {
			return -EBUSY;
		}
	}

	LIST_ADD(&current->locks, lock);

	return _proc_lockObtained(current, lock);
}


static int _proc_lockTry(thread_t *current, lock_t *lock)
{
	int ret;

	if (lock->attr.protocol == PH_LOCK_PROTO_PRIOCEILING && current->priorityBase < lock->attr.prioceiling) {
		return -EINVAL;
	}

	ret = _proc_lockTryRaw(current, lock);
	if ((ret == EOK) || (ret == -EOWNERDEAD)) {
		if (lock->attr.protocol == PH_LOCK_PROTO_PRIOCEILING) {
			_proc_threadSetPriority(current, _proc_threadGetPriority(current));
		}
	}

	return ret;
}


int proc_lockTry(lock_t *lock)
{
	thread_t *current;
	spinlock_ctx_t lsc;
	spinlock_ctx_t tcsc;
	int err;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &lsc);
	hal_spinlockSet(&threads_common.spinlock, &tcsc);

	current = _proc_current();

	err = _proc_lockTry(current, lock);

	hal_spinlockClear(&threads_common.spinlock, &tcsc);
	hal_spinlockClear(&lock->spinlock, &lsc);

	return err;
}


/* WARN: lock is already obtained when returning with EOK (handed off during _proc_lockUnlock()) */
static int _proc_lockWaitWake(lock_t *lock, u8 interruptible, spinlock_ctx_t *sc, spinlock_ctx_t *scp, time_t timeout)
{
	thread_t *current = _proc_current();
	int err = EOK;

	for (;;) {
		if ((interruptible != 0U) && ((current->exit != 0U) || (err == -EINTR))) {
			/* lock->owner == NULL can happen when thread_destroy is called on lock owner and current */
			if (lock->owner == NULL || lock->owner != current) {
				return -EINTR;
			}
			/* else: we got the lock, we shouldn't return EINTR */
		}
		else {
			_proc_threadEnqueue(&lock->queue, timeout, interruptible);
			/*
			 * FIXME: too many spinlocks. Make current->exit atomic and shrink the
			 * critical section of threads_common.spinlock to just the _proc_threadEnqueue()?
			 */
			hal_spinlockClear(&lock->spinlock, sc);
			err = hal_cpuReschedule(&threads_common.spinlock, scp);
			hal_spinlockSet(&lock->spinlock, scp);
			hal_spinlockSet(&threads_common.spinlock, sc);
		}

		if (lock->owner == current) {
			return EOK;
		}

		if (err == -ETIME) {
			return err;
		}
	}
}


/* protocol-unaware variant of `_proc_lockSet` */
static int _proc_lockSetRaw(lock_t *lock, u8 interruptible, spinlock_ctx_t *scp)
{
	thread_t *current;
	spinlock_ctx_t sc;
	int ret = EOK, tid;

	hal_spinlockSet(&threads_common.spinlock, &sc);

	current = _proc_current();
	tid = proc_getTid(current);

	_trace_eventLockSetEnter(lock, tid);

	if ((lock->attr.type == PH_LOCK_ERRORCHECK) && (lock->owner == current)) {
		ret = -EDEADLK;
	}
	else {
		ret = _proc_lockTryRaw(current, lock);
	}

	if (ret == -EBUSY) {
		ret = _proc_lockWaitWake(lock, interruptible, &sc, scp, 0);
		if (ret == EOK) {
			ret = _proc_lockObtained(current, lock);
		}
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);

	_trace_eventLockSetExit(lock, tid, ret);
	return ret;
}


static int _proc_lockSetEx(lock_t *lock, u8 interruptible, spinlock_ctx_t *scp, time_t timeout)
{
	thread_t *current;
	spinlock_ctx_t sc;
	int ret = EOK, tid;

	hal_spinlockSet(&threads_common.spinlock, &sc);

	current = _proc_current();
	tid = proc_getTid(current);

	_trace_eventLockSetEnter(lock, tid);

	if ((lock->attr.type == PH_LOCK_ERRORCHECK) && (lock->owner == current)) {
		ret = -EDEADLK;
	}
	else {
		ret = _proc_lockTry(current, lock);
	}

	if (ret == -EBUSY) {
		LIB_ASSERT(lock->owner != current, "lock: %s, pid: %d, tid: %d, deadlock on itself",
				lock->name, (current->process != NULL) ? process_getPid(current->process) : 0, proc_getTid(current));

		/* Try to boost owner's priority for the wait phase */
		if ((lock->attr.protocol == PH_LOCK_PROTO_INHERIT) && (current->priority < lock->owner->priority)) {
			_proc_threadSetPriority(lock->owner, current->priority);
		}

		/* Owner from another sched window - let it run in window 0 until it releases the lock */
		if (proc_getSchedWindowId(lock->owner->process) != proc_getSchedWindowId(current->process)) {
			_proc_threadSetKernelWindowUpgrade(lock->owner, 1U);
		}

		ret = _proc_lockWaitWake(lock, interruptible, &sc, scp, timeout);
		if (ret == EOK) {
			ret = _proc_lockObtained(current, lock);
		}
		else {
			/* Lock not obtained, revert the potential priority boost */
			if ((lock->attr.protocol == PH_LOCK_PROTO_INHERIT) && (lock->owner != NULL) && (lock->owner != current)) {
				_proc_threadSetPriority(lock->owner, _proc_threadGetPriority(lock->owner));
			}
			/* Revert the potential window borrow (current is already removed from the lock queue) */
			if ((lock->owner != NULL) && (lock->owner != current)) {
				_proc_threadSetKernelWindowUpgrade(lock->owner, _proc_threadGetLockKernelWindowUpgrade(lock->owner));
			}
		}
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);

	_trace_eventLockSetExit(lock, tid, ret);
	return ret;
}


static int _proc_lockSet(lock_t *lock, u8 interruptible, spinlock_ctx_t *scp)
{
	return _proc_lockSetEx(lock, interruptible, scp, 0);
}


int proc_lockSet(lock_t *lock)
{
	spinlock_ctx_t sc;
	int err;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &sc);

	err = _proc_lockSet(lock, 0U, &sc);

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


int proc_lockSetTimeoutable(lock_t *lock, time_t timeout)
{
	spinlock_ctx_t sc;
	int err;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &sc);

	err = _proc_lockSetEx(lock, 1U, &sc, timeout);

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


int proc_lockSetInterruptible(lock_t *lock)
{
	spinlock_ctx_t sc;
	int err;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &sc);

	err = _proc_lockSet(lock, 1U, &sc);

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


/* Assumes `lock->spinlock` and `threads_common.spinlock` are set. */
static int _proc_lockUnlock(lock_t *lock, int doForceUnlock)
{
	thread_t *owner = lock->owner, *current;
	int ret = 0;
	priority_t lockPriority;

	current = _proc_current();

	_trace_eventLockClear(lock, proc_getTid(current));

	LIB_ASSERT(LIST_BELONGS(&owner->locks, lock) != 0, "lock: %s, owner pid: %d, owner tid: %d, lock is not on the list",
			lock->name, (owner->process != NULL) ? process_getPid(owner->process) : 0, proc_getTid(owner));

	if (doForceUnlock == UNLOCK_TRY) {
		if ((lock->attr.type == PH_LOCK_ERRORCHECK) || (lock->attr.type == PH_LOCK_RECURSIVE) || (lock->attr.robust == PH_LOCK_ROBUST)) {
			if (lock->owner != current) {
				return -EPERM;
			}
		}
	}

	if (lock->attr.robust == PH_LOCK_ROBUST) {
		/*
		 * Don't make the lock irrecoverable on force unlock (thread death).
		 * POSIX says that if the owner of inconsistent lock dies, the
		 * inconsistency should be passed to the next lock owner.
		 */
		if ((doForceUnlock != UNLOCK_FORCE) && (lock->consistency == LOCK_INCONSISTENT)) {
			lock->consistency = LOCK_NOT_RECOVERABLE;
		}

		if ((doForceUnlock == UNLOCK_FORCE) && (lock->consistency == LOCK_CONSISTENT)) {
			lock->consistency = LOCK_INCONSISTENT;
		}
	}

	if ((lock->attr.type == PH_LOCK_RECURSIVE) && (lock->depth > 0U)) {
		if (doForceUnlock == UNLOCK_TRY) {
			lock->depth--;
			if (lock->depth != 0U) {
				return 0;
			}
		}
		else {
			lock->depth = 0U;
		}
	}

	LIST_REMOVE(&owner->locks, lock);
	if (lock->queue != NULL) {
		/* Calculate appropriate priority, wakeup waiting thread and give it a lock */
		lock->owner = lock->queue;
		lockPriority = _proc_lockGetPriority(lock);
		if (lockPriority < lock->owner->priority) {
			_proc_threadSetPriority(lock->queue, lockPriority);
		}
		_proc_threadDequeue(lock->owner);
		LIST_ADD(&lock->owner->locks, lock);
		/* New owner may have waiters from another window too */
		_proc_threadSetKernelWindowUpgrade(lock->owner, _proc_threadGetLockKernelWindowUpgrade(lock->owner));
		ret = 1;
	}
	else {
		lock->owner = NULL;
	}

	/* Restore previous owner priority */
	_proc_threadSetPriority(owner, _proc_threadGetPriority(owner));
	/* Return previous owner to its window if it got kernel window upgrade. */
	_proc_threadSetKernelWindowUpgrade(owner, _proc_threadGetLockKernelWindowUpgrade(owner));

	LIB_ASSERT(current->priority <= current->priorityBase, "pid: %d, tid: %d, basePrio: %d, priority degraded (%d)",
			(current->process != NULL) ? process_getPid(current->process) : 0, proc_getTid(current), current->priorityBase,
			current->priority);

	return ret;
}


static void proc_lockForceUnlock(lock_t *lock, int doYield)
{
	spinlock_ctx_t scp, sc;
	int ret = 0;

	hal_spinlockSet(&lock->spinlock, &scp);
	if (lock->owner != NULL) {
		hal_spinlockSet(&threads_common.spinlock, &sc);
		ret = _proc_lockUnlock(lock, UNLOCK_FORCE);
		hal_spinlockClear(&threads_common.spinlock, &sc);
	}

	hal_spinlockClear(&lock->spinlock, &scp);
	if ((ret > 0) && (doYield != UNLOCK_DONT_YIELD)) {
		(void)hal_cpuReschedule(NULL, NULL);
	}

	LIB_ASSERT(ret >= 0, "lock: %s, force unlocking failed (%d)", lock->name, ret);
}


static int _proc_lockClear(lock_t *lock)
{
	spinlock_ctx_t sc;
	int ret;

#ifdef DEBUG_THREADS
	thread_t *current = proc_current();

	LIB_ASSERT_THREADS(lock->owner != NULL, "lock: %s, pid: %d, tid: %d, unlock on not locked lock",
			lock->name, (current->process != NULL) ? process_getPid(current->process) : 0, proc_getTid(current));

	LIB_ASSERT_THREADS(lock->owner == current, "lock: %s, pid: %d, tid: %d, owner: %d, unlocking someone's else lock",
			lock->name, (current->process != NULL) ? process_getPid(current->process) : 0,
			proc_getTid(current), proc_getTid(lock->owner));
#endif

	if (lock->owner == NULL) {
		return -EPERM;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);
	ret = _proc_lockUnlock(lock, UNLOCK_TRY);
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return ret;
}


int proc_lockClear(lock_t *lock)
{
	spinlock_ctx_t sc;
	int err;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	(void)hal_spinlockSet(&lock->spinlock, &sc);

	err = _proc_lockClear(lock);
	if (err > 0) {
		hal_spinlockClear(&lock->spinlock, &sc);
		(void)hal_cpuReschedule(NULL, NULL);
		return EOK;
	}

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


int proc_lockSet2(lock_t *l1, lock_t *l2)
{
	int err;

	err = proc_lockSet(l1);
	if (err < 0) {
		return err;
	}

	while (proc_lockTry(l2) < 0) {
		(void)proc_lockClear(l1);
		err = proc_lockSet(l2);
		if (err < 0) {
			return err;
		}
		swap(l1, l2);
	}

	return EOK;
}


int proc_clockTimeoutToAbsTime(int clock, time_t timeout, time_t *rabstime)
{
	time_t offs, abstime = 0;

	if ((clock != PH_CLOCK_REALTIME) && (clock != PH_CLOCK_MONOTONIC) && (clock != PH_CLOCK_RELATIVE)) {
		return -EINVAL;
	}

	if (timeout < 0) {
		return -EINVAL;
	}

	if (timeout == 0) {
		*rabstime = 0;
		return EOK;
	}

	switch (clock) {
		case PH_CLOCK_REALTIME:
			proc_gettime(&abstime, &offs);
			if (abstime + offs > timeout) {
				return -ETIME;
			}
			*rabstime = timeout - offs;
			break;

		case PH_CLOCK_MONOTONIC:
			proc_gettime(&abstime, NULL);
			if (abstime > timeout) {
				return -ETIME;
			}
			*rabstime = timeout;
			break;

		case PH_CLOCK_RELATIVE:
			proc_gettime(&abstime, NULL);
			if (TIME_T_MAX - abstime < timeout) {
				abstime = TIME_T_MAX;
			}
			else {
				abstime += timeout;
			}
			*rabstime = abstime;
			break;

		default:
			return -EINVAL;
	}

	return EOK;
}


int proc_lockWait(thread_t **queue, lock_t *lock, time_t timeout)
{
	spinlock_ctx_t sc;
	int err, lockErr;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &sc);

	err = _proc_lockClear(lock);
	if (err >= 0) {
		err = proc_threadWaitInterruptible(queue, &lock->spinlock, timeout, &sc);
		if (err != -EINTR) {
			lockErr = _proc_lockSet(lock, 0U, &sc);
			if (lockErr < 0) {
				err = lockErr;
			}
		}
	}

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


int proc_lockConsistent(lock_t *lock)
{
	spinlock_ctx_t sc;
	int err = EOK;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	if (lock->attr.robust != PH_LOCK_ROBUST) {
		return -EINVAL;
	}

	hal_spinlockSet(&lock->spinlock, &sc);

	if (lock->owner != proc_current()) {
		err = -EPERM;
	}
	else if (lock->consistency != LOCK_INCONSISTENT) {
		err = -EINVAL;
	}
	else {
		lock->consistency = LOCK_CONSISTENT;
	}

	hal_spinlockClear(&lock->spinlock, &sc);

	return err;
}


/* prioceiling == PH_GET_PRIO retrieves current priority ceiling for the lock without obtaining it */
int proc_lockPrioCeiling(lock_t *lock, int prioceiling, int *res)
{
	spinlock_ctx_t sc;
	int err, resCeiling;

	if (hal_started() == 0) {
		return -EINVAL;
	}

	if ((prioceiling != PH_GET_PRIO) && ((prioceiling < MIN_PRIO) || (prioceiling > MAX_PRIO))) {
		return -EINVAL;
	}

	if ((prioceiling == PH_GET_PRIO) && (res == NULL)) {
		return -EINVAL;
	}

	if (lock->attr.protocol != PH_LOCK_PROTO_PRIOCEILING) {
		return -EINVAL;
	}

	if (prioceiling != PH_GET_PRIO) {
		hal_spinlockSet(&lock->spinlock, &sc);
		err = _proc_lockSetRaw(lock, 0, &sc);
		if (err < 0) {
			hal_spinlockClear(&lock->spinlock, &sc);
			return err;
		}
		hal_spinlockClear(&lock->spinlock, &sc);

		/* parasoft-suppress-next-line MISRAC2012-RULE_10_3-b "__atomic_exchange_1 uses unsigned char but __atomic_exchange_n requires first two arg types to match." */
		resCeiling = (int)__atomic_exchange_n(&lock->attr.prioceiling, (signed char)prioceiling, __ATOMIC_RELAXED);

		(void)proc_lockClear(lock);
	}
	else {
		resCeiling = (int)__atomic_load_n(&lock->attr.prioceiling, __ATOMIC_RELAXED);
	}

	if (res != NULL) {
		*res = resCeiling;
	}

	return EOK;
}


int proc_lockDone(lock_t *lock)
{
	proc_lockForceUnlock(lock, UNLOCK_DONT_YIELD);
	hal_spinlockDestroy(&lock->spinlock);
	return EOK;
}


int proc_lockInit(lock_t *lock, const struct lockAttr *attr, const char *name)
{
	hal_spinlockCreate(&lock->spinlock, "lock.spinlock");
	lock->owner = NULL;
	lock->queue = NULL;
	lock->name = name;
	lock->epoch = -1;
	lock->consistency = LOCK_CONSISTENT;

	hal_memcpy(&lock->attr, attr, sizeof(struct lockAttr));

	return EOK;
}


int _proc_lockSetTraceEpoch(lock_t *lock, int epoch)
{
	int prev;

	prev = lock->epoch;
	lock->epoch = epoch;

	return prev;
}


/*
 * Initialization
 */


static void threads_idlethr(void *arg)
{
	time_t wakeup;
	spinlock_ctx_t sc;

	for (;;) {
		/* Scrub any potential kernel logs (wake up readers) */
		log_scrubTry();

		if (hal_cpuLowPowerAvail() != 0) {
			hal_spinlockSet(&threads_common.spinlock, &sc);
			wakeup = _proc_nextWakeup();

			if (wakeup > (2 * SYSTICK_INTERVAL)) {
				hal_cpuLowPower(wakeup, &threads_common.spinlock, &sc);
				continue;
			}
			hal_spinlockClear(&threads_common.spinlock, &sc);
		}
		hal_cpuHalt();
	}
}


void proc_threadsDump(priority_t priority)
{
	thread_t *t;
	spinlock_ctx_t sc;
	int sidx = (int)priority + PRIO_OFFSET;
	size_t idx = (size_t)sidx;
	size_t window;

	/* Strictly needed - no lock can be taken
	 * while threads_common.spinlock is being
	 * held! */
	log_disable();

	lib_printf("threads: ");
	hal_spinlockSet(&threads_common.spinlock, &sc);

	for (window = 0U; window < syspage_schedulerConfig()->windowCnt; ++window) {
		t = threads_common.windows[window]->ready[idx];
		do {
			lib_printf("[%p(%u)] ", t, window);

			if (t == NULL) {
				break;
			}

			t = t->next;
		} while (t != threads_common.windows[window]->ready[idx]);
	}
	hal_spinlockClear(&threads_common.spinlock, &sc);

	lib_printf("\n");


	return;
}


/* call with threads_common.lock set */
static inline int _proc_calculateVmem(thread_t *thread)
{
	int vmem = 0;
	map_entry_t *entry;

#ifdef NOMMU
	if (thread->process != NULL) {
		(void)proc_lockSet(&thread->process->lock);
		entry = thread->process->entries;
		if (entry != NULL) {
			do {
				vmem += (int)entry->size;
				entry = entry->next;
			} while (entry != thread->process->entries);
		}
		(void)proc_lockClear(&thread->process->lock);
	}
#else /* !NOMMU */
	vm_map_t *map;

	/* @FIXME(michal.lach): no synchronization around changing memory map */
	if (thread->process != NULL) {
		map = thread->process->mapp;
	}
	else {
		map = threads_common.kmap;
	}

	if (map != NULL) {
		(void)proc_lockSet(&map->lock);

		entry = lib_treeof(map_entry_t, linkage, lib_rbMinimum(map->tree.root));
		while (entry != NULL) {
			vmem += (int)entry->size;
			entry = lib_treeof(map_entry_t, linkage, lib_rbNext(&entry->linkage));
		}

		(void)proc_lockClear(&map->lock);
	}
#endif

	return vmem;
}


/* call with threads_common.lock set */
static void _proc_threadInfo(thread_t *thread, unsigned int flags, threadinfo_t *info)
{
	time_t now, cpuTime = 0, userTime = 0, sysTime = 0;
	spinlock_ctx_t sc;

	if ((thread == NULL) || (info == NULL)) {
		return;
	}

	info->ppid = 0;
	if (thread->process != NULL) {
		info->pid = process_getPid(thread->process);
	}
	else {
		info->pid = 0;
	}

	if ((flags & PH_THREADINFO_BASIC) != 0U) {
		hal_spinlockSet(&threads_common.spinlock, &sc);
		now = _proc_gettimeRaw();

		info->tid = (unsigned int)proc_getTid(thread);
		info->priority = (int)thread->priorityBase;
		info->state = (int)thread->state;

		_threads_cpuTimeOfThread(thread, &cpuTime, &userTime, &sysTime);

		if (now != thread->startTime) {
			info->load = (int)((cpuTime * 1000) / (now - thread->startTime));
		}
		else {
			info->load = 0;
		}

		if (thread->state == READY && thread->maxWait < now - thread->readyTime) {
			info->wait = now - thread->readyTime;
		}
		else {
			info->wait = thread->maxWait;
		}

		info->cpuTime = cpuTime;
		info->sysTime = sysTime;

		hal_spinlockClear(&threads_common.spinlock, &sc);
	}

	if ((flags & PH_THREADINFO_NAME) != 0U) {
		if (thread->process != NULL) {
			process_getName(thread->process, info->name, sizeof(info->name));
		}
		else {
			hal_memcpy(info->name, "[idle]", sizeof("[idle]"));
		}
	}

	if ((flags & PH_THREADINFO_VMEM) != 0U) {
		info->vmem = _proc_calculateVmem(thread);
	}
}


int proc_cpuTime(const thread_t *t, int perThread, time_t *cpuTime, time_t *userTime, time_t *sysTime)
{
	spinlock_ctx_t sc;
	time_t total = 0, user = 0, sys = 0;
	const thread_t *thread;

	if ((perThread == 0) && (t->process == NULL)) {
		/* A thread of no process - only its own time can be asked for */
		return -EINVAL;
	}

	hal_spinlockSet(&threads_common.spinlock, &sc);

	if (perThread != 0) {
		_threads_cpuTimeOfThread(t, &total, &user, &sys);
	}
	else {
		/* What the threads that are gone ran, plus what the ones still here have run */
		total = t->process->cpuTime;
		user = t->process->userTime;
		sys = t->process->sysTime;

		thread = t->process->threads;
		if (thread != NULL) {
			do {
				_threads_cpuTimeOfThread(thread, &total, &user, &sys);
				thread = thread->procnext;
			} while (thread != t->process->threads);
		}
	}

	hal_spinlockClear(&threads_common.spinlock, &sc);

	if (cpuTime != NULL) {
		*cpuTime = total;
	}

	if (userTime != NULL) {
		*userTime = user;
	}

	if (sysTime != NULL) {
		*sysTime = sys;
	}

	return EOK;
}


int proc_threadsInfo(int tid, unsigned int flags, int n, threadinfo_t *info)
{
	int count = 0, j;
	thread_t *t;
	pid_t ppid;

	(void)proc_lockSet(&threads_common.lock);

	if (tid == PH_THREADINFO_THREADS_ALL) {
		t = lib_treeof(thread_t, idlinkage, lib_rbMinimum(threads_common.id.root));

		while (t != NULL) {
			if ((flags & PH_THREADINFO_OPT_THREADCOUNT) == 0U) {
				if (count >= n) {
					break;
				}

				_proc_threadInfo(t, flags, &info[count]);
			}

			t = lib_treeof(thread_t, idlinkage, lib_idtreeNext(&t->idlinkage.linkage));
			count++;
		}
	}
	else {
		t = lib_treeof(thread_t, idlinkage, lib_idtreeFind(&threads_common.id, tid));
		if (t == NULL) {
			(void)proc_lockClear(&threads_common.lock);
			return -ENOENT;
		}

		if ((flags & PH_THREADINFO_OPT_THREADCOUNT) == 0U) {
			if (n < 1) {
				(void)proc_lockClear(&threads_common.lock);
				return -EINVAL;
			}

			_proc_threadInfo(t, flags, info);
		}

		count++;
	}

	(void)proc_lockClear(&threads_common.lock);

	if ((flags & PH_THREADINFO_PPID) != 0U && ((flags & PH_THREADINFO_OPT_THREADCOUNT) == 0U)) {
		for (j = 0; j < count; j++) {
			ppid = posix_getppid(info[j].pid);
			if (ppid > 0) {
				info[j].ppid = ppid;
			}
		}
	}

	return count;
}


void proc_threadsIter(unsigned int flags, proc_threadsListFn_t cb, void *arg)
{
	thread_t *t;
	threadinfo_t info;

	(void)proc_lockSet(&threads_common.lock);

	flags |= PH_THREADINFO_TID;

	t = lib_treeof(thread_t, idlinkage, lib_rbMinimum(threads_common.id.root));
	while (t != NULL) {
		_proc_threadInfo(t, flags, &info);

		if (cb != NULL) {
			/*
			 * FIXME(michal.lach): ppid info requests are ignored as callback
			 * are invoked with threads_common.lock taken.
			 */
			cb(arg, &info);
		}

		t = lib_treeof(thread_t, idlinkage, lib_idtreeNext(&t->idlinkage.linkage));
	}

	(void)proc_lockClear(&threads_common.lock);
}


int proc_threadsOther(thread_t *t)
{
	int ret;
	spinlock_ctx_t sc;

	LIB_ASSERT(t != NULL, "null thread");

	hal_spinlockSet(&threads_common.spinlock, &sc);
	/* Assumes t is not NULL and belongs to a process */
	ret = (t->procnext != t) ? 1 : 0;
	hal_spinlockClear(&threads_common.spinlock, &sc);

	return ret;
}


int proc_schedInfo(int policy, sched_info_t *info)
{
	if (policy != SCHED_FIFO && policy != SCHED_RR && policy != SCHED_OTHER) {
		return -EINVAL;
	}

	if (policy != SCHED_RR) {
		return -ENOTSUP;
	}

	info->interval = SYSTICK_INTERVAL;
	info->minPriority = MIN_PRIO;
	info->maxPriority = MAX_PRIO;

	return EOK;
}


int proc_schedGet(thread_t *t, sched_params_t *params)
{
	spinlock_ctx_t sc;
	int priority, priorityBase;

	hal_spinlockSet(&threads_common.spinlock, &sc);
	priority = (int)t->priority;
	priorityBase = (int)t->priorityBase;
	hal_spinlockClear(&threads_common.spinlock, &sc);

	params->priority = priority;
	params->priorityBase = priorityBase;
	params->policy = SCHED_RR;

	return EOK;
}


int proc_schedSet(thread_t *t, int policy, sched_params_t *params)
{
	if (policy != SCHED_FIFO && policy != SCHED_RR && policy != SCHED_OTHER) {
		return -EINVAL;
	}

	if (policy != SCHED_RR) {
		return -ENOTSUP;
	}

	if (params->priorityBase == PH_GET_PRIO) {
		return -EINVAL;
	}

	return proc_threadPriority(t, params->priorityBase, NULL);
}


int _threads_init(vm_map_t *kmap, vm_object_t *kernel)
{
	unsigned int i, ncpus = hal_cpuGetCount();
	size_t cnt;

	threads_common.kmap = kmap;
	threads_common.ghosts = NULL;
	threads_common.reaper = NULL;
	threads_common.utcoffs = 0;
	threads_common.idcounter = 0;
	threads_common.prev = 0;

	(void)proc_lockInit(&threads_common.lock, &proc_lockAttrDefault, "threads.common");

	for (i = 0U; i < sizeof(threads_common.stackCanary); ++i) {
		threads_common.stackCanary[i] = ((i & 1U) != 0U) ? 0xaaU : 0x55U;
	}

	/* Initialize scheduler queues and sleeping trees for each scheduling window */
	LIB_ASSERT_ALWAYS(((syspage_schedulerConfig()->flags & (unsigned int)sFlagCommonCycle) != 0U) || (syspage_schedulerConfig()->cycleCnt == hal_cpuGetCount()),
			"syspage scheduler configuration mismatches actual CPU count (%u vs %u)",
			syspage_schedulerConfig()->cycleCnt, hal_cpuGetCount());

	cnt = syspage_schedulerConfig()->windowCnt + 1U; /* +1 for kernel threads window */
	threads_common.windows = vm_kmalloc(sizeof(sched_window_t *) * cnt);
	if (threads_common.windows == NULL) {
		return -ENOMEM;
	}
	/* Merge windows that share a partition */
	threads_common.claimGen = 0;
	for (i = 0; i < cnt; i++) {
		if (i == 0U) {
			threads_common.windows[i] = &threads_common.window0;
		}
		else {
			threads_common.windows[i] = vm_kmalloc(sizeof(sched_window_t));
			if (threads_common.windows[i] == NULL) {
				return -ENOMEM;
			}
		}
		/* Initialize scheduler queue */
		threads_common.windows[i]->readyBitmask = 0;
		hal_memset(threads_common.windows[i]->ready, 0, sizeof(threads_common.windows[i]->ready));

		/* Initialize sleeping tree */
		lib_rbInit(&threads_common.windows[i]->sleeping, threads_sleepcmp, NULL);
		threads_common.windows[i]->sleepMin = NO_WAKEUP;
		threads_common.windows[i]->sleepMinClaimed = (unsigned int)-1;
	}

	lib_idtreeInit(&threads_common.id);

	lib_printf("proc: Initializing thread scheduler, priorities=%u\n", NPRIOS);

	hal_spinlockCreate(&threads_common.spinlock, "threads.spinlock");

	/* Initialize per CPU scheduler state (before the first thread is created) */
	/* parasoft-suppress-next-line MISRAC2012-DIR_4_7 "return value of hal_cpuGetCount() is always the same, false positive" */
	threads_common.cpus = vm_kmalloc(sizeof(*threads_common.cpus) * ncpus);
	if (threads_common.cpus == NULL) {
		return -ENOMEM;
	}
#ifdef HAL_TIMER_WAKEUP_SHARED
	threads_common.timerArmedAt = 0;
#endif
	for (i = 0; i < ncpus; i++) {
		if ((syspage_schedulerConfig()->flags & (unsigned int)sFlagCommonCycle) != 0U) {
			threads_common.cpus[i].cycle = syspage_schedulerConfig()->cycles[0];
		}
		else {
			threads_common.cpus[i].cycle = syspage_schedulerConfig()->cycles[i];
		}
		threads_common.cpus[i].bgWindow = threads_common.windows[threads_common.cpus[i].cycle->bgId];
		threads_common.cpus[i].actWindow = 0U;
		threads_common.cpus[i].claimGen = threads_common.claimGen;
		threads_common.cpus[i].timerRearm = 1U;
	}

	/* Allocate and initialize current threads array */
	/* parasoft-suppress-next-line MISRAC2012-DIR_4_7 "return value of hal_cpuGetCount() is always the same, false positive" */
	threads_common.current = (thread_t **)vm_kmalloc(sizeof(thread_t *) * ncpus);
	if (threads_common.current == NULL) {
		return -ENOMEM;
	}

#ifdef CPUTIME_SPLIT_ENABLE
	/* parasoft-suppress-next-line MISRAC2012-DIR_4_7 "return value of hal_cpuGetCount() is always the same, false positive" */
	threads_common.cpuSpinlock = (spinlock_t *)vm_kmalloc(sizeof(spinlock_t) * ncpus);
	if (threads_common.cpuSpinlock == NULL) {
		/* TODO: implement proper panic on init failure */
		return -ENOMEM;
	}

	for (i = 0; i < ncpus; i++) {
		hal_spinlockCreate(&threads_common.cpuSpinlock[i], "threads.cpuTimeLock");
	}
#endif

	/* Run idle thread on every cpu */
	for (i = 0; i < ncpus; i++) {
		threads_common.current[i] = NULL;
		(void)proc_threadCreate(NULL, threads_idlethr, NULL, MAX_PRIO, (size_t)SIZE_KSTACK, NULL, 0, 0, NULL);
	}

	/* Install scheduler on clock interrupt */
#ifdef PENDSV_IRQ
	hal_memset(&threads_common.pendsvHandler, 0, sizeof(threads_common.pendsvHandler));
	threads_common.pendsvHandler.f = threads_schedule;
	threads_common.pendsvHandler.n = PENDSV_IRQ;
	(void)hal_interruptsSetHandler(&threads_common.pendsvHandler);
#endif

	hal_memset(&threads_common.timeintrHandler, 0, sizeof(threads_common.timeintrHandler));
	(void)hal_timerRegister(threads_timeintr, NULL, &threads_common.timeintrHandler);

	/* workaround for sparcv8leon which does not set up SYSTICK timer */
	hal_timerSetWakeup((unsigned int)SYSTICK_INTERVAL);
	return EOK;
}
