/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * System timer driver
 *
 * Copyright 2021, 2023 Phoenix Systems
 * Author: Hubert Buczynski, Aleksander Kaminski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "hal/armv7a/armv7a.h"
#include "hal/pmap.h"
#include "hal/timer.h"
#include "hal/spinlock.h"
#include "hal/string.h"
#include "config.h"

#include "zynq.h"

#define TTC_BASE             0xf8001000U
#define TIMER_SRC_CLK_CPU_1x 111111115U /* Hz */

static struct {
	volatile u32 *ttc;
	intr_handler_t handler;
	volatile time_t jiffies;

	u32 ticksPerFreq;
	spinlock_t sp;

	/* Exact reciprocal of the cycles -> us divisor (ticksPerFreq * CPU count), see hal_timerCyc2us() */
	u64 cyc2usMul;
	u32 cyc2usShift;
} timer_common;


/* clang-format off */
enum {
	clk_ctrl = 0, clk_ctrl2, clk_ctrl3, cnt_ctrl, cnt_ctrl2, cnt_ctrl3, cnt_value, cnt_value2, cnt_value3, interval_val, interval_cnt2, interval_cnt3,
	match0, match1_cnt2, match1_cnt3, match1, match2_cnt2, match2_cnt3, match2, match3_cnt2, match3_cnt3, isr, irq_reg2, irq_reg3, ier, irq_en2,
	irq_en3, ev_ctrl_t1, ev_ctrl_t2, ev_ctrl_t3, ev_reg1, ev_reg2, ev_reg3
};
/* clang-format on */


static int _timer_irqHandler(unsigned int n, cpu_context_t *ctx, void *arg)
{
	(void)n;
	(void)arg;
	(void)ctx;

	spinlock_ctx_t sc;
	hal_spinlockSet(&timer_common.sp, &sc);
	/* Interval IRQ */
	if ((*(timer_common.ttc + isr) & 1U) != 0U) {
		timer_common.jiffies += (time_t)timer_common.ticksPerFreq;
	}

	hal_spinlockClear(&timer_common.sp, &sc);

	u32 nextID = hal_cpuGetID() + 1U;
	u32 nextTargetCPU = (nextID == hal_cpuGetCount()) ? 1U : (1UL << nextID);
	_zynq_interrupts_setCPU(n, nextTargetCPU);
	hal_cpuDataSyncBarrier();

	return 0;
}


/* High 64 bits of a 64x64-bit product */
static inline u64 timer_umulh64(u64 a, u64 b)
{
	u32 a0 = (u32)a, a1 = (u32)(a >> 32), b0 = (u32)b, b1 = (u32)(b >> 32);
	u64 p00 = (u64)a0 * b0, p01 = (u64)a0 * b1, p10 = (u64)a1 * b0, p11 = (u64)a1 * b1;
	u64 mid = (p00 >> 32) + (u32)p01 + (u32)p10;

	return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}


/*
 * Precomputes m = ceil(2^(63 + l) / d), l = ceil(log2(d)), so that for any n < 2^63:
 * n / d == (n * m) >> (63 + l) (m * d - 2^(63 + l) < d <= 2^l, Granlund-Montgomery).
 */
static void timer_cyc2usInit(void)
{
	u32 d = timer_common.ticksPerFreq * hal_cpuGetCount();
	u32 l = 0;
	u64 rem, x1, x0;

	if (d < 2U) {
		timer_common.cyc2usMul = 0;
		return;
	}

	while (((u64)1 << l) < (u64)d) {
		l++;
	}

	/* Long division of 2^(63 + l) = 2^(l - 1) * 2^64 by d, 2^(l - 1) < d */
	rem = (u64)1 << (l - 1U);
	x1 = (rem << 32) / d;
	rem = (rem << 32) % d;
	x0 = (rem << 32) / d;
	rem = (rem << 32) % d;

	timer_common.cyc2usMul = (x1 << 32) | x0;
	if (rem != 0U) {
		timer_common.cyc2usMul++;
	}
	timer_common.cyc2usShift = l - 1U;
}


static time_t hal_timerCyc2us(time_t cyc)
{
	/* Called on every clock read - avoid the 64-bit division by a runtime value (libgcc call) */
	if (timer_common.cyc2usMul != 0U) {
		return (time_t)(timer_umulh64((u64)cyc * 1000U, timer_common.cyc2usMul) >> timer_common.cyc2usShift);
	}

	return (cyc * 1000LL) / ((time_t)timer_common.ticksPerFreq * (time_t)hal_cpuGetCount());
}


static time_t hal_timerGetCyc(void)
{
	spinlock_ctx_t sc;
	time_t jiffies, cnt;

	hal_spinlockSet(&timer_common.sp, &sc);
	cnt = (time_t)(*(timer_common.ttc + cnt_value));
	jiffies = timer_common.jiffies;

	/* Check if there's pending jiffies increment */
	if ((*(timer_common.ttc + isr) & 1U) != 0U) {
		/* ISR register is clear on read, we have to update jiffies now */
		timer_common.jiffies += (time_t)timer_common.ticksPerFreq;

		/* Timer might've just wrapped-around,
		 * take counter value again */
		jiffies = timer_common.jiffies;
		cnt = (time_t)(*(timer_common.ttc + cnt_value));
	}
	hal_spinlockClear(&timer_common.sp, &sc);

	return jiffies + cnt;
}


void hal_timerSetWakeup(u32 waitUs)
{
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


static void hal_timerSetPrescaler(u32 freq)
{
	u32 ticks = TIMER_SRC_CLK_CPU_1x / freq;
	u32 prescaler = 0;

	while ((ticks >= 0xffffU) && (prescaler < 0x10U)) {
		prescaler++;
		ticks /= 2U;
	}

	if (prescaler != 0U) {
		/* Enable and set prescaler */
		prescaler--;
		*(timer_common.ttc + clk_ctrl) = (*(timer_common.ttc + clk_ctrl) & ~0x1fU) | (prescaler << 1);
		*(timer_common.ttc + clk_ctrl) |= 0x1U;
	}

	timer_common.ticksPerFreq = ticks;
}


char *hal_timerFeatures(char *features, size_t len)
{
	(void)hal_strncpy(features, "Using Triple Timer Counter", len);
	features[len - 1U] = '\0';
	return features;
}


void _hal_timerInit(u32 interval)
{
	timer_common.ttc = _pmap_halMapDevice(TTC_BASE, 0, SIZE_PAGE);
	timer_common.jiffies = 0;

	/* Disable timer */
	*(timer_common.ttc + clk_ctrl) = 0;

	/* Reset count control register */
	*(timer_common.ttc + cnt_ctrl) = 0x00000021;

	/* Reset registers */
	*(timer_common.ttc + interval_val) = 0;
	*(timer_common.ttc + interval_cnt2) = 0;
	*(timer_common.ttc + interval_cnt3) = 0;
	*(timer_common.ttc + match0) = 0;
	*(timer_common.ttc + match1_cnt2) = 0;
	*(timer_common.ttc + match2_cnt3) = 0;
	*(timer_common.ttc + ier) = 0;
	*(timer_common.ttc + isr) = 0x1f;

	/* Reset counters and restart counting */
	*(timer_common.ttc + cnt_ctrl) = 0x10;

	hal_timerSetPrescaler(interval * hal_cpuGetCount());
	timer_cyc2usInit();

	hal_spinlockCreate(&timer_common.sp, "timer");
	timer_common.handler.f = _timer_irqHandler;
	timer_common.handler.n = TIMER_IRQ_ID;
	timer_common.handler.data = NULL;
	(void)hal_interruptsSetHandler(&timer_common.handler);

	*(timer_common.ttc + interval_val) |= timer_common.ticksPerFreq & 0xffffU;

	/* Reset counter */
	*(timer_common.ttc + cnt_ctrl) = 0x2;
	/* Enable interval irq timer */
	*(timer_common.ttc + ier) = 0x1;
}
