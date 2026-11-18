/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Scheduler hot-path profiling (DEBUG/ANALYSIS ONLY, DO NOT MERGE)
 *
 * Copyright 2026 Phoenix Systems
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/hal.h"
#include "include/errno.h"
#include "lib/lib.h"
#include "proc/schedprof.h"


#ifdef SCHED_PROF

schedprof_t schedprof_common;


static const char *const schedprof_statNames[sp_count] = {
	[sp_gettime] = "gettime",
	[sp_setwakeup] = "setwakeup",
	[sp_schedule] = "schedule",
	[sp_timeintr] = "timeintr",
	[sp_staleNow] = "staleNow",
	[sp_sleepPath] = "sleepPath",
	[sp_irqToSched] = "irqToSched",
	[sp_lateUs] = "lateUs[us]",
};


static const char *const schedprof_cntNames[sc_count] = {
	[sc_schedule] = "schedule",
	[sc_timeintr] = "timeintr",
	[sc_timeintrWoke] = "timeintrWoke",
	[sc_timeintrEarly] = "timeintrEarly",
	[sc_setwakeup] = "setwakeup",
	[sc_gettime] = "gettime",
	[sc_sleep] = "sleep",
};


static u32 schedprof_getPMCR(void)
{
	u32 v;
	__asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(v));
	return v;
}


static void schedprof_dump(void)
{
	unsigned int i;
	const schedprof_stat_t *s;
	u64 avgx100;
	u32 pmcr = schedprof_getPMCR();

	/* Stable, grep-able format: "SP <kind> <name> ..." */
	lib_printf("SP begin level=%d pmcr=0x%x cycScale=%u\n", SCHED_PROF, pmcr, ((pmcr & (1U << 3)) != 0U) ? 64U : 1U);
	for (i = 0; i < (unsigned int)sp_count; i++) {
		s = &schedprof_common.stat[i];
		avgx100 = (s->cnt != 0U) ? ((s->sum * 100U) / s->cnt) : 0U;
		lib_printf("SP stat %s cnt=%u sum=%llu avg=%llu.%02llu min=%u max=%u\n",
				schedprof_statNames[i], s->cnt, s->sum, avgx100 / 100U, avgx100 % 100U,
				(s->cnt != 0U) ? s->min : 0U, s->max);
	}
	for (i = 0; i < (unsigned int)sc_count; i++) {
		lib_printf("SP cnt %s %u\n", schedprof_cntNames[i], schedprof_common.counter[i]);
	}
	lib_printf("SP end\n");
}


int proc_schedprofCtl(int op)
{
	switch (op) {
		case SCHEDPROF_RESET:
			/* Single-core analysis only - masking IRQs is enough to not race with the probes */
			hal_cpuDisableInterrupts();
			hal_memset(&schedprof_common, 0, sizeof(schedprof_common));
			hal_cpuEnableInterrupts();
			return 0;

		case SCHEDPROF_DUMP:
			schedprof_dump();
			return 0;

		default:
			return -EINVAL;
	}
}

#else


int proc_schedprofCtl(int op)
{
	(void)op;
	return -ENOSYS;
}

#endif
