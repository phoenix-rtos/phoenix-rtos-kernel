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
	[sp_schedSelect] = "schedSelect",
	[sp_schedSwitch] = "schedSwitch",
	[sp_schedTail] = "schedTail",
};


static const char *const schedprof_cntNames[sc_count] = {
	[sc_schedule] = "schedule",
	[sc_schedSame] = "schedSame",
	[sc_timeintr] = "timeintr",
	[sc_timeintrWoke] = "timeintrWoke",
	[sc_timeintrEarly] = "timeintrEarly",
	[sc_wokeUnclaimed] = "wokeUnclaimed",
	[sc_setwakeup] = "setwakeup",
	[sc_setwakeupSkip] = "setwakeupSkip",
	[sc_gettime] = "gettime",
	[sc_sleep] = "sleep",
};


/* Enables the cycle counter (if not running yet), returns its scale (cycles per unit, 0 = no counter) */
static unsigned int schedprof_cycInit(void)
{
#if defined(__ARM_ARCH_7A__) || defined(__ARM_ARCH_7R__) || defined(__ARM_ARCH_8R__)
	u32 pmcr;

	/* Keep PMCR.D (div64) as set by the benchmark (pctl_cpuperfmon), only make sure the counter runs */
	__asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
	if ((pmcr & 1U) == 0U) {
		pmcr |= 1U;
		__asm__ volatile("mcr p15, 0, %0, c9, c12, 0" ::"r"(pmcr));
	}
	__asm__ volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"(1UL << 31)); /* PMCNTENSET.C */
	__asm__ volatile("isb");

	return ((pmcr & (1U << 3)) != 0U) ? 64U : 1U;
#elif defined(__aarch64__)
	u64 pmcr;

	__asm__ volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
	if ((pmcr & 1U) == 0U) {
		pmcr |= 1U;
		__asm__ volatile("msr pmcr_el0, %0" ::"r"(pmcr));
	}
	__asm__ volatile("msr pmcntenset_el0, %0" ::"r"(1UL << 31));
	__asm__ volatile("isb");

	return ((pmcr & (1U << 3)) != 0U) ? 64U : 1U;
#elif defined(__ARM_ARCH_7M__) || defined(__ARM_ARCH_7EM__) || defined(__ARM_ARCH_8M_MAIN__) || defined(__ARM_ARCH_8_1M_MAIN__)
	/* DEMCR.TRCENA, then DWT_CTRL.CYCCNTENA (Cortex-M7 may additionally need DWT_LAR unlocked) */
	*(volatile u32 *)0xe000edfcU |= 1UL << 24;
	*(volatile u32 *)0xe0001000U |= 1U;

	return 1U;
#elif defined(__i386__) || defined(__riscv)
	return 1U;
#else
	return 0U;
#endif
}


static void schedprof_dump(void)
{
	unsigned int i;
	const schedprof_stat_t *s;
	u64 avgx100;

	/* Stable, grep-able format: "SP <kind> <name> ..." */
	lib_printf("SP begin level=%d cycSrc=%s cycScale=%u\n", SCHED_PROF, SCHEDPROF_CYC_SRC, schedprof_cycInit());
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
			(void)schedprof_cycInit();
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
