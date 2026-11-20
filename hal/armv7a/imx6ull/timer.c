/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * System timer driver
 *
 * Copyright 2018 Phoenix Systems
 * Author: Aleksander Kaminski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/armv7a/armv7a.h"
#include "hal/timer.h"
#include "hal/spinlock.h"
#include "hal/string.h"
#include "hal/pmap.h"
#include "config.h"

static struct {
	volatile u32 *epit1;
	volatile u32 *gpt1;

	volatile u32 timerhi;
	u64 lastCyc; /* Last value returned by hal_timerGetCyc() - detects a wrap-around with the overflow IRQ still pending */
	u32 epitCr; /* Shadow of EPIT1 CR (only the kernel modifies it) - saves a device read per wakeup programming */

	intr_handler_t wakeuph;
	intr_handler_t timerh;
} timer_common;


/*
 * imx6ull is single core - masking IRQs is enough to keep the timer IRQ handlers (timerhi,
 * epitCr) out. A spinlock would add ldrex/strex and two barriers to every clock read and wakeup
 * programming - the barrier on release also stalls until the EPIT write reaches the peripheral.
 */
_Static_assert(NUM_CPUS == 1, "timer state is protected by masking IRQs - single core only");


static inline u32 timer_irqSave(void)
{
	u32 cpsr;

	/* clang-format off */
	__asm__ volatile (
		"mrs %[cpsr], cpsr\n"
		"cpsid if\n"
	: [cpsr] "=r" (cpsr)
	:
	: "memory");
	/* clang-format on */

	return cpsr;
}


static inline void timer_irqRestore(u32 cpsr)
{
	/* clang-format off */
	__asm__ volatile (
		"msr cpsr_c, %[cpsr]\n"
	:
	: [cpsr] "r" (cpsr)
	: "memory");
	/* clang-format on */
}


/* clang-format off */
enum { epit_cr = 0, epit_sr, epit_lr, epit_cmpr, epit_cnr };


enum { gpt_cr = 0, gpt_pr, gpt_sr, gpt_ir, gpt_ocr1, gpt_ocr2, gpt_ocr3, gpt_icr1, gpt_icr2, gpt_cnt };
/* clang-format on */


static int timer_wakeupIrqHandler(unsigned int n, cpu_context_t *ctx, void *arg)
{
	/* Clear irq flag and turn off timer */
	/* Will be turned on again in the threads_timeitr via hal_setWakeup */

	timer_common.epitCr &= ~1U;
	*(timer_common.epit1 + epit_cr) = timer_common.epitCr;
	*(timer_common.epit1 + epit_sr) = 1;
	hal_cpuDataSyncBarrier();
	hal_cpuInstrBarrier();

	return 0;
}


static int timer_overflowIrqHandler(unsigned int n, cpu_context_t *ctx, void *arg)
{
	/* Handle GPT1 wrap-around */
	*(timer_common.gpt1 + gpt_sr) |= 1UL << 5;
	++timer_common.timerhi;

	return 0;
}


static time_t hal_timerCyc2us(time_t cyc)
{
	return cyc / 66LL;
}


static time_t hal_timerGetCyc(void)
{
	u32 reg, cpsr;
	unsigned long long ret;

	cpsr = timer_irqSave();
	reg = *(timer_common.gpt1 + gpt_cnt);
	ret = ((u64)timer_common.timerhi << 32) | reg;
	/*
	 * Counter wrapped but the overflow IRQ is still pending (timerhi not incremented yet) - the
	 * result would go back in time. Detected without reading GPT SR (a slow device read on
	 * every clock read): the clock is read far more often than the counter wraps (65 s at 66 MHz,
	 * at least on every tick), so going back in time can only mean a pending wrap.
	 */
	if (ret < timer_common.lastCyc) {
		ret += 1ULL << 32;
	}
	timer_common.lastCyc = ret;
	timer_irqRestore(cpsr);

	return (time_t)ret;
}


void hal_timerSetWakeup(u32 waitUs)
{
	u32 cyc, cpsr;

	if (waitUs == 0U) {
		++waitUs;
	}

	cyc = waitUs * 66U;

	cpsr = timer_irqSave();
	/* IOVW is set: writing LR also reloads a running counter, enabling is needed only after the IRQ */
	*(timer_common.epit1 + epit_lr) = cyc;
	if ((timer_common.epitCr & 1U) == 0U) {
		timer_common.epitCr |= 1U;
		*(timer_common.epit1 + epit_cr) = timer_common.epitCr;
	}
	timer_irqRestore(cpsr);
}


time_t hal_timerGetUs(void)
{
	time_t ret = hal_timerGetCyc();

	return hal_timerCyc2us(ret);
}


int hal_timerRegister(intrFn_t f, void *data, intr_handler_t *h)
{
	h->f = f;
	h->n = TIMER_IRQ_ID;
	h->data = data;

	return hal_interruptsSetHandler(h);
}


char *hal_timerFeatures(char *features, size_t len)
{
	(void)hal_strncpy(features, "Using EPIT and GPT timers", len);
	features[len - 1U] = '\0';
	return features;
}


void _hal_timerInit(u32 interval)
{
	timer_common.epit1 = _pmap_halMapDevice(EPIT_BASE, 0, SIZE_PAGE);
	timer_common.gpt1 = _pmap_halMapDevice(GPT_BASE, 0, SIZE_PAGE);
	timer_common.timerhi = 0;
	timer_common.lastCyc = 0;

	timer_common.wakeuph.data = NULL;
	timer_common.wakeuph.n = TIMER_IRQ_ID;
	timer_common.wakeuph.f = timer_wakeupIrqHandler;

	(void)hal_interruptsSetHandler(&timer_common.wakeuph);

	timer_common.timerh.data = NULL;
	timer_common.timerh.n = GPT_IRQ;
	timer_common.timerh.f = timer_overflowIrqHandler;

	(void)hal_interruptsSetHandler(&timer_common.timerh);

	/* Input clock 66 MHz, prescaler for both timers is set to 1 */

	*(timer_common.epit1 + epit_cr) |= 1UL << 16;
	while ((*(timer_common.epit1 + epit_cr) & (1UL << 16)) != 0U) {
		;
	}
	*(timer_common.epit1 + epit_cmpr) = 0;
	*(timer_common.epit1 + epit_cr) |= (1UL << 17) | 1U;
	*(timer_common.epit1 + epit_lr) = (1000U * 1000U) / interval;
	*(timer_common.epit1 + epit_cr) &= ~1U;
	timer_common.epitCr = 0x016a000eU;
	*(timer_common.epit1 + epit_cr) = timer_common.epitCr;
	timer_common.epitCr |= 1U;
	*(timer_common.epit1 + epit_cr) = timer_common.epitCr;

	*(timer_common.gpt1 + gpt_cr) &= ~1U;
	*(timer_common.gpt1 + gpt_ir) &= ~0x3fU;
	*(timer_common.gpt1 + gpt_pr) = 0x00U;
	*(timer_common.gpt1 + gpt_sr) = 0x1fU;
	*(timer_common.gpt1 + gpt_ir) |= 1U << 5;
	*(timer_common.gpt1 + gpt_cr) = (1UL << 9) | (1U << 6) | (0x7U << 3);
	*(timer_common.gpt1 + gpt_cr) |= 1U;
}
