/*
 * Phoenix-RTOS
 *
 * Operating system kernel
 *
 * Ports
 *
 * Copyright 2017, 2018, 2023 Phoenix Systems
 * Author: Jakub Sejdak, Pawel Pisarczyk, Aleksander Kaminski
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef _PH_PROC_PORT_H_
#define _PH_PROC_PORT_H_

#include "hal/hal.h"
#include "include/syspage.h"
#include "lib/lib.h"
#include "msg.h"
#include "process.h"
#include "threads.h"


typedef struct _port_t {
	idnode_t linkage;
	struct _port_t *next;
	struct _port_t *prev;

	idtree_t rid;

	kmsg_t *kmessages;
	process_t *owner;
	syspage_named_port_t *namedPort;
	int refs, closed;

	spinlock_t spinlock;
	lock_t lock;
	thread_t *threads;
	msg_t *current;
} port_t;

/* FIXME - use int for port handle.
 * Or even better, use dedicated type. */

int proc_portCreate(u32 *id);


void proc_portDestroy(u32 port);


void proc_portsDestroy(process_t *proc);


port_t *proc_portGet(u32 id);


void port_put(port_t *p, int destroy);


msg_rid_t proc_portRidAlloc(port_t *p, kmsg_t *kmsg);


kmsg_t *proc_portRidGet(port_t *p, msg_rid_t rid);


/* Inline - checked on every message send and receive */
static inline int proc_isPortAllowed(const port_t *port, const process_t *process, int isRecv)
{
	unsigned int allowMask;

	if ((process == NULL) || (process->partition == NULL)) {
		return 1;
	}

	if (port->namedPort != NULL) {
		allowMask = (isRecv != 0) ? port->namedPort->recvMask : port->namedPort->sendMask;
		return ((allowMask & (1UL << process->partition->config->id)) != 0U) ? 1 : 0;
	}

	return ((port->owner == NULL) || (port->owner->partition == NULL) || (port->owner->partition == process->partition)) ? 1 : 0;
}


void _port_init(void);


#endif
