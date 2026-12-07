/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Userspace interrupts handling
 *
 * Copyright 2017 Phoenix Systems
 * Author: Aleksander Kaminski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PH_PROC_USERINTR_H_
#define _PH_PROC_USERINTR_H_

#include "hal/hal.h"
#include "resource.h"


typedef int (*userintrFn_t)(unsigned int n, void *arg);

typedef struct _userintr_t {
	resource_t resource;
	intr_handler_t handler;
	process_t *process;
	userintrFn_t f;
	void *arg;
	u32 *futex;
} userintr_t;


void userintr_put(userintr_t *ui);


/* futex, if not NULL, is incremented and woken after each handled interrupt */
int userintr_setHandler(unsigned int n, userintrFn_t f, void *arg, u32 *futex);


userintr_t *userintr_active(void);


void _userintr_init(void);

#endif
