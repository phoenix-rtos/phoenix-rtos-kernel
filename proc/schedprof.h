/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Scheduler hot-path profiling (DEBUG/ANALYSIS ONLY, DO NOT MERGE)
 *
 * Enabled with SCHED_PROF=y (make variable) -> -DSCHED_PROF=<level>
 *   level 1: per-path durations, timer lateness, event counters
 *   level 2: + cost of every clock read (hal_timerGetUs) and timer programming (hal_timerSetWakeup)
 *
 * All probes run with threads_common.spinlock held / interrupts disabled, single-core targets assumed
 * (stats are global, not per-CPU).
 *
 * Copyright 2026 Phoenix Systems
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PROC_SCHEDPROF_H_
#define _PROC_SCHEDPROF_H_

#include "hal/hal.h"


/* sys_schedprof() operations */
#define SCHEDPROF_RESET 0
#define SCHEDPROF_DUMP  1


#ifdef SCHED_PROF

typedef struct {
	u32 cnt;
	u32 min;
	u32 max;
	u64 sum;
} schedprof_stat_t;


/* Durations, all in PMU cycle-counter ticks unless stated otherwise */
enum {
	sp_gettime,    /* [L2] single _proc_gettimeRaw() */
	sp_setwakeup,  /* [L2] single hal_timerSetWakeup() */
	sp_schedule,   /* _threads_schedule() entry -> exit */
	sp_timeintr,   /* threads_timeintr() entry -> exit */
	sp_staleNow,   /* sampling `now` used to compute the timer interval -> hal_timerSetWakeup() (adds to wakeup lateness) */
	sp_sleepPath,  /* proc_threadSleep() entry -> hal_cpuReschedule() call (sleep syscall part before scheduler) */
	sp_irqToSched, /* threads_timeintr() entry (that woke a thread) -> _threads_schedule() exit */
	sp_lateUs,     /* [us] timeintr `now` - earliest woken thread wakeup time */
	sp_count
};


/* Event counters */
enum {
	sc_schedule,      /* _threads_schedule() calls */
	sc_timeintr,      /* threads_timeintr() calls */
	sc_timeintrWoke,  /* threads_timeintr() calls that woke at least one thread */
	sc_timeintrEarly, /* threads_timeintr() calls with a sleeper pending but not yet due (fired early/too soon) */
	sc_setwakeup,     /* hal_timerSetWakeup() calls */
	sc_gettime,       /* _proc_gettimeRaw() calls */
	sc_sleep,         /* proc_threadSleep() calls */
	sc_count
};


typedef struct {
	schedprof_stat_t stat[sp_count];
	u32 counter[sc_count];
	u32 tStaleNow;    /* cycle stamp when `now` for the next timer interval was sampled */
	u32 tIrqWoke;     /* cycle stamp of the timeintr that woke a thread, 0 = none pending */
	time_t wokeFirst; /* earliest wakeup time of threads woken by current timeintr, -1 = none */
	u32 tSleep;       /* cycle stamp of proc_threadSleep() entry */
} schedprof_t;


extern schedprof_t schedprof_common;


static inline u32 schedprof_cyc(void)
{
#if defined(__ARM_ARCH_7A__)
	u32 v;
	/* PMCCNTR - note PMCR.D (div64) may be set by the benchmark */
	__asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
	return v;
#else
#error "SCHED_PROF: cycle counter not implemented for this architecture"
#endif
}


static inline void schedprof_add(unsigned int id, u32 val)
{
	schedprof_stat_t *s = &schedprof_common.stat[id];

	if ((s->cnt == 0U) || (val < s->min)) {
		s->min = val;
	}
	if (val > s->max) {
		s->max = val;
	}
	s->sum += val;
	s->cnt++;
}


static inline void schedprof_since(unsigned int id, u32 start)
{
	schedprof_add(id, schedprof_cyc() - start);
}


#define SCHEDPROF_CNT(c)           (schedprof_common.counter[(c)]++)
#define SCHEDPROF_DECL_T0          u32 schedprof_t0 = schedprof_cyc()
#define SCHEDPROF_SINCE_T0(id)     schedprof_since((id), schedprof_t0)
#define SCHEDPROF_STAMP(field)     (schedprof_common.field = schedprof_cyc())
#define SCHEDPROF_SINCE(id, field) schedprof_since((id), schedprof_common.field)
#define SCHEDPROF_ADD(id, val)     schedprof_add((id), (u32)(val))

#if SCHED_PROF >= 2
#define SCHEDPROF_L2_DECL_T0      u32 schedprof_t1 = schedprof_cyc()
#define SCHEDPROF_L2_SINCE_T0(id) schedprof_since((id), schedprof_t1)
#else
#define SCHEDPROF_L2_DECL_T0
#define SCHEDPROF_L2_SINCE_T0(id)
#endif

/* Wraps hal_timerSetWakeup() call: counts, measures its cost and the stale-`now` window */
#define SCHEDPROF_SETWAKEUP(wakeupExpr) \
	do { \
		SCHEDPROF_L2_DECL_T0; \
		SCHEDPROF_SINCE(sp_staleNow, tStaleNow); \
		SCHEDPROF_CNT(sc_setwakeup); \
		hal_timerSetWakeup(wakeupExpr); \
		SCHEDPROF_L2_SINCE_T0(sp_setwakeup); \
	} while (0)

/* Wraps hal_timerSetWakeup() call whose value is always overwritten before it can matter (no stale-`now` stat) */
#define SCHEDPROF_SETWAKEUP_OVERRIDDEN(wakeupExpr) \
	do { \
		SCHEDPROF_L2_DECL_T0; \
		SCHEDPROF_CNT(sc_setwakeup); \
		hal_timerSetWakeup(wakeupExpr); \
		SCHEDPROF_L2_SINCE_T0(sp_setwakeup); \
	} while (0)

/* To be called at the very end of _threads_schedule() */
#define SCHEDPROF_SCHED_EXIT() \
	do { \
		if (schedprof_common.tIrqWoke != 0U) { \
			SCHEDPROF_SINCE(sp_irqToSched, tIrqWoke); \
			schedprof_common.tIrqWoke = 0U; \
		} \
		SCHEDPROF_SINCE_T0(sp_schedule); \
	} while (0)

#else /* !SCHED_PROF */

#define SCHEDPROF_CNT(c)
#define SCHEDPROF_DECL_T0
#define SCHEDPROF_SINCE_T0(id)
#define SCHEDPROF_STAMP(field)
#define SCHEDPROF_SINCE(id, field)
#define SCHEDPROF_ADD(id, val)
#define SCHEDPROF_L2_DECL_T0
#define SCHEDPROF_L2_SINCE_T0(id)
#define SCHEDPROF_SETWAKEUP(wakeupExpr)            hal_timerSetWakeup(wakeupExpr)
#define SCHEDPROF_SETWAKEUP_OVERRIDDEN(wakeupExpr) hal_timerSetWakeup(wakeupExpr)
#define SCHEDPROF_SCHED_EXIT()

#endif /* SCHED_PROF */


/* Returns -ENOSYS when profiling is not compiled in */
int proc_schedprofCtl(int op);


#endif
