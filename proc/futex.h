/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Futexes
 *
 * Copyright 2026 Phoenix Systems
 * Author: Adam Greloch
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PROC_FUTEX_H_
#define _PROC_FUTEX_H_

#include "hal/hal.h"
#include "include/threads.h"
#include "process.h"


int proc_futexWait(u32 *uaddr, u32 val, time_t timeout, int clock);


/* Safe in interrupt context, doesn't reschedule */
int proc_futexWake(process_t *process, u32 *uaddr, int n);


/* packedAttr holds struct lockAttr, its type is ignored */
int proc_futexLock(u32 *uaddr, u32 packedAttr, time_t timeout, int clock);


int proc_futexUnlock(u32 *uaddr);


int proc_futexCtl(u32 *uaddr, int op);


/* Drops the state kept for robust and priority ceiling futexes of the process */
void proc_futexCleanup(process_t *process);


void _futex_init(void);


#endif
