/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Exception handling
 *
 * Copyright 2017 Phoenix Systems
 * Author: Pawel Pisarczyk, Jakub Sejdak
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <board_config.h>

#include "hal/exceptions.h"
#include "hal/cpu.h"
#include "hal/console.h"
#include "hal/string.h"
#include "config.h"

#define SIZE_FPUCTX (16U * sizeof(u32))

static struct {
	excHandlerFn_t handler;
} hal_exception_common;


/* parasoft-suppress-next-line MISRAC2012-RULE_8_6 "Definition in assembly" */
void hal_exceptionJump(unsigned int n, exc_context_t *ctx, excHandlerFn_t handler);


void hal_exceptionsDumpContext(char *buff, exc_context_t *ctx, unsigned int n)
{
	static const char *mnemonics[] = {
		"0 #InitialSP", "1 #Reset", "2 #NMI", "3 #HardFault",
		"4 #MemMgtFault", "5 #BusFault", "6 #UsageFault", "7 #",
		"8 #", "9 #", "10 #", "11 #SVC",
		"12 #Debug", "13 #", "14 #PendSV", "15 #SysTick"
	};
	size_t i = 0;
	u32 msp = (u32)ctx + sizeof(*ctx);
	u32 psp = ctx->psp;
	cpu_hwContext_t *hwctx;

	/* If we came from userspace HW ctx in on psp stack */
	if (ctx->excret == RET_THREAD_PSP) {
		hwctx = (void *)ctx->psp;
		msp -= sizeof(cpu_hwContext_t);
		psp += sizeof(cpu_hwContext_t);
#ifdef CPU_IMXRT /* FIXME - check if FPU was enabled instead */
		psp += SIZE_FPUCTX;
#endif
	}
	else {
		hwctx = &ctx->mspctx;
#ifdef CPU_IMXRT
		msp += SIZE_FPUCTX;
#endif
	}

	n &= 0xfU;

	(void)hal_strcpy(buff, "\nException: ");
	(void)hal_strcpy(buff += hal_strlen(buff), mnemonics[n]);
	(void)hal_strcpy(buff += hal_strlen(buff), "\n");
	buff += hal_strlen(buff);

	i += hal_i2s(" r0=", &buff[i], hwctx->r0, 16U, 1U);
	i += hal_i2s("  r1=", &buff[i], hwctx->r1, 16U, 1U);
	i += hal_i2s("  r2=", &buff[i], hwctx->r2, 16U, 1U);
	i += hal_i2s("  r3=", &buff[i], hwctx->r3, 16U, 1U);

	i += hal_i2s("\n r4=", &buff[i], ctx->r4, 16U, 1U);
	i += hal_i2s("  r5=", &buff[i], ctx->r5, 16U, 1U);
	i += hal_i2s("  r6=", &buff[i], ctx->r6, 16U, 1U);
	i += hal_i2s("  r7=", &buff[i], ctx->r7, 16U, 1U);

	i += hal_i2s("\n r8=", &buff[i], ctx->r8, 16U, 1U);
	i += hal_i2s("  r9=", &buff[i], ctx->r9, 16U, 1U);
	i += hal_i2s(" r10=", &buff[i], ctx->r10, 16U, 1U);
	i += hal_i2s(" r11=", &buff[i], ctx->r11, 16U, 1U);

	i += hal_i2s("\nr12=", &buff[i], hwctx->r12, 16U, 1U);
	i += hal_i2s(" psr=", &buff[i], hwctx->psr, 16U, 1U);
	i += hal_i2s("  lr=", &buff[i], hwctx->lr, 16U, 1U);
	i += hal_i2s("  pc=", &buff[i], hwctx->pc, 16U, 1U);

	i += hal_i2s("\npsp=", &buff[i], psp, 16U, 1U);
	i += hal_i2s(" msp=", &buff[i], msp, 16U, 1U);
	i += hal_i2s(" exr=", &buff[i], ctx->excret, 16U, 1U);
	i += hal_i2s(" bfa=", &buff[i], *(u32 *)0xe000ed38U, 16U, 1U);

	i += hal_i2s("\ncfs=", &buff[i], *(u32 *)0xe000ed28U, 16U, 1U);
	i += hal_i2s(" mma=", &buff[i], *(u32 *)0xe000ed34U, 16U, 1U);

	buff[i++] = '\n';

	buff[i] = '\0';
}


__attribute__((noreturn)) static void exceptions_fatal(unsigned int n, exc_context_t *ctx)
{
	char buff[SIZE_CTXDUMP];

	hal_cpuDisableInterrupts();

	hal_exceptionsDumpContext(buff, ctx, n);
	hal_consolePrint(ATTR_BOLD, buff);

#ifdef NDEBUG
	hal_cpuReboot();
#else
	for (;;) {
		hal_cpuHalt();
	}
#endif
}


/* parasoft-suppress-next-line MISRAC2012-RULE_8_4 "Usage in assembly" */
void exceptions_dispatch(unsigned int n, exc_context_t *ctx)
{
	if ((hal_exception_common.handler != NULL) &&
			((ctx->excret & (1U << 2)) != 0U)) {

		/* Need to enter the kernel by returning to the
		 * thread mode. Otherwise we won't be able to
		 * enable interrupts. */
		hal_exceptionJump(n, ctx, hal_exception_common.handler);
	}

	/*
	 * NOTE: in case of EXC_UNDEFINED implementation, threads_setupUserReturn()
	 * has to be called before returning to userspace to avoid fault loop
	 * with installed signal handlers.
	 */

	/* Early exception, exception in kernel or proc module
	 * handler failed to kill the process and we're back
	 * here. This is a fatal error, crash the system */
	exceptions_fatal(n, ctx);
}


ptr_t hal_exceptionsPC(exc_context_t *ctx)
{
	cpu_hwContext_t *hwctx;

	if (ctx->excret == RET_THREAD_PSP) {
		hwctx = (void *)ctx->psp;
	}
	else {
		hwctx = &ctx->mspctx;
	}

	return hwctx->pc;
}


int hal_exceptionSupervisorMode(exc_context_t *ctx)
{
	return ((ctx->excret & (1U << 2)) == 0U) ? 1 : 0;
}


vm_prot_t hal_exceptionsFaultType(unsigned int n, exc_context_t *ctx)
{
	return 0;
}


void *hal_exceptionsFaultAddr(unsigned int n, exc_context_t *ctx)
{
	return NULL;
}


int hal_exceptionsSetHandler(unsigned int n, excHandlerFn_t handler)
{
#ifndef KERNEL_REBOOT_ON_EXCEPTION
	/* Instruction trapping TODO, handle general fault for now */
	if (n == EXC_DEFAULT) {
		hal_exception_common.handler = handler;
	}
#endif

	return 0;
}


void _hal_exceptionsInit(void)
{
	hal_exception_common.handler = NULL;
}
